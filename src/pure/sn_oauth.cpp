#include "sn_oauth.hpp"

#include "sn_error.hpp"

#include "datazoo/oauth2/loopback.hpp"

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <openssl/x509.h>

#include <chrono>
#include <cstring>
#include <memory>
#include <stdexcept>

namespace duckdb {
namespace servicenow {

namespace {

const char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

std::string Hex(const unsigned char *bytes, size_t n) {
	static const char digits[] = "0123456789abcdef";
	std::string out;
	out.reserve(n * 2);
	for (size_t i = 0; i < n; i++) {
		out += digits[bytes[i] >> 4];
		out += digits[bytes[i] & 15];
	}
	return out;
}

using KeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;

int NoPassphrase(char *, int, int, void *) {
	return 0; // never prompt on a terminal
}

KeyPtr ReadKey(const std::string &pem) {
	if (pem.find("ENCRYPTED") != std::string::npos) {
		throw std::invalid_argument("the private key is encrypted; decrypt it with: openssl pkey -in <file> -out <file>");
	}
	std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())), BIO_free);
	KeyPtr key(bio ? PEM_read_bio_PrivateKey(bio.get(), nullptr, NoPassphrase, nullptr) : nullptr, EVP_PKEY_free);
	if (!key) {
		throw std::invalid_argument(
		    "the file is not a PEM private key (-----BEGIN PRIVATE KEY----- or -----BEGIN RSA PRIVATE KEY-----)");
	}
	if (EVP_PKEY_base_id(key.get()) != EVP_PKEY_RSA) {
		throw std::invalid_argument("the private key is not an RSA key; ServiceNow's JWT bearer grant signs with RS256");
	}
	return key;
}

} // namespace

std::string Base64Url(const std::string &bytes) {
	std::string out;
	auto at = [&](size_t k) { return static_cast<uint32_t>(static_cast<unsigned char>(bytes[k])); };
	size_t i = 0;
	for (; i + 2 < bytes.size(); i += 3) {
		uint32_t n = (at(i) << 16) | (at(i + 1) << 8) | at(i + 2);
		out += kAlphabet[(n >> 18) & 63];
		out += kAlphabet[(n >> 12) & 63];
		out += kAlphabet[(n >> 6) & 63];
		out += kAlphabet[n & 63];
	}
	const size_t rest = bytes.size() - i;
	if (rest == 1) {
		uint32_t n = at(i) << 16;
		out += kAlphabet[(n >> 18) & 63];
		out += kAlphabet[(n >> 12) & 63];
	} else if (rest == 2) {
		uint32_t n = (at(i) << 16) | (at(i + 1) << 8);
		out += kAlphabet[(n >> 18) & 63];
		out += kAlphabet[(n >> 12) & 63];
		out += kAlphabet[(n >> 6) & 63];
	}
	return out;
}

std::string Base64UrlDecode(const std::string &text) {
	if (text.size() % 4 == 1) {
		throw std::invalid_argument("not base64url");
	}
	std::string out;
	uint32_t buffer = 0;
	int bits = 0;
	for (char c : text) {
		const char *p = c ? std::strchr(kAlphabet, c) : nullptr;
		if (!p) {
			throw std::invalid_argument("not base64url");
		}
		buffer = ((buffer << 6) | static_cast<uint32_t>(p - kAlphabet)) & 0xFFFFFF;
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			out += static_cast<char>((buffer >> bits) & 0xFF);
		}
	}
	return out;
}

std::string Sha256Hex(const std::string &bytes) {
	unsigned char digest[SHA256_DIGEST_LENGTH];
	SHA256(reinterpret_cast<const unsigned char *>(bytes.data()), bytes.size(), digest);
	return Hex(digest, sizeof(digest));
}

std::string TokenIdentity(const IdentityInput &in) {
	datazoo::oauth2::LoginParts parts;
	parts.provider = in.provider;
	parts.site = in.instance;
	parts.client_id = in.client_id;
	parts.scope = in.scope;
	parts.certificate = in.client_cert_sha256;
	if (in.provider == "authorization_code") {
		parts.login = in.login_id; // the login, not its refresh token: rotations keep the identity
	} else if (in.provider == "jwt_bearer") {
		datazoo::oauth2::LoginParts user;
		user.provider = in.client_secret;
		user.site = in.jwt_subject;
		user.client_id = in.jwt_key_id;
		user.certificate = in.private_key_sha256;
		parts.login = datazoo::oauth2::LoginIdentity(user);
	} else {
		parts.login = in.client_secret;
	}
	return datazoo::oauth2::LoginIdentity(parts);
}

void CheckPrivateKey(const std::string &private_pem) {
	ReadKey(private_pem);
}

std::string MakeAssertion(const JwtRequest &req, const std::string &private_pem) {
	auto key = ReadKey(private_pem);
	const int64_t now =
	    req.now ? req.now
	            : std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
	unsigned char random[16];
	if (RAND_bytes(random, sizeof(random)) != 1) {
		throw std::runtime_error("no random bytes for the JWT id");
	}
	std::string header = "{\"alg\":\"RS256\",\"typ\":\"JWT\"";
	if (!req.key_id.empty()) {
		header += ",\"kid\":\"" + JsonEscaped(req.key_id) + "\"";
	}
	header += "}";
	// iat 30 s back: a local clock a little ahead of the instance's must not make the assertion "issued in the future"
	const std::string claims = "{\"iss\":\"" + JsonEscaped(req.client_id) + "\",\"sub\":\"" + JsonEscaped(req.subject) +
	                           "\",\"aud\":\"" + JsonEscaped(req.client_id) + "\",\"iat\":" + std::to_string(now - 30) +
	                           ",\"exp\":" + std::to_string(now + req.lifetime) + ",\"jti\":\"" +
	                           Hex(random, sizeof(random)) + "\"}";
	const std::string input = Base64Url(header) + "." + Base64Url(claims);

	std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
	auto data = reinterpret_cast<const unsigned char *>(input.data());
	size_t length = 0;
	if (!ctx || EVP_DigestSignInit(ctx.get(), nullptr, EVP_sha256(), nullptr, key.get()) != 1 ||
	    EVP_DigestSign(ctx.get(), nullptr, &length, data, input.size()) != 1) {
		throw std::runtime_error("signing the JWT assertion failed");
	}
	std::string signature(length, '\0');
	if (EVP_DigestSign(ctx.get(), reinterpret_cast<unsigned char *>(&signature[0]), &length, data, input.size()) != 1) {
		throw std::runtime_error("signing the JWT assertion failed");
	}
	signature.resize(length);
	return input + "." + Base64Url(signature);
}

std::string CheckClientCertificate(const std::string &cert_pem, const std::string &key_pem) {
	std::unique_ptr<BIO, decltype(&BIO_free)> cbio(BIO_new_mem_buf(cert_pem.data(), static_cast<int>(cert_pem.size())), BIO_free);
	std::unique_ptr<X509, decltype(&X509_free)> cert(cbio ? PEM_read_bio_X509(cbio.get(), nullptr, NoPassphrase, nullptr) : nullptr,
	                                                 X509_free);
	if (!cert) {
		throw std::invalid_argument("CLIENT_CERT_PATH is not a PEM certificate (-----BEGIN CERTIFICATE-----)");
	}
	if (key_pem.find("ENCRYPTED") != std::string::npos) {
		throw std::invalid_argument("CLIENT_KEY_PATH is encrypted; decrypt it with: openssl pkey -in <file> -out <file>");
	}
	std::unique_ptr<BIO, decltype(&BIO_free)> kbio(BIO_new_mem_buf(key_pem.data(), static_cast<int>(key_pem.size())), BIO_free);
	KeyPtr key(kbio ? PEM_read_bio_PrivateKey(kbio.get(), nullptr, NoPassphrase, nullptr) : nullptr, EVP_PKEY_free);
	if (!key) {
		throw std::invalid_argument("CLIENT_KEY_PATH is not a PEM private key");
	}
	if (X509_check_private_key(cert.get(), key.get()) != 1) {
		throw std::invalid_argument("CLIENT_KEY_PATH does not belong to CLIENT_CERT_PATH");
	}
	unsigned char digest[EVP_MAX_MD_SIZE];
	unsigned int length = 0;
	X509_digest(cert.get(), EVP_sha256(), digest, &length);
	return Hex(digest, length);
}

void CheckRedirect(const std::string &uri) {
	try {
		const auto r = datazoo::oauth2::ParseRedirect(uri);
		if (r.host != "[::1]" && r.port != 0) { // an OAuth application is registered with one exact address
			return;
		}
	} catch (std::invalid_argument &) {
	}
	throw std::invalid_argument("REDIRECT_URI must be an http://localhost or http://127.0.0.1 address with a port (got '" + uri + "')");
}

} // namespace servicenow
} // namespace duckdb
