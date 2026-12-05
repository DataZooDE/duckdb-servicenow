#include "sn_oauth.hpp"

#include "sn_error.hpp"
#include "sn_url.hpp"
#include "yyjson.hpp"

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <openssl/x509.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <stdexcept>

using namespace duckdb_yyjson; // NOLINT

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

std::string Str(yyjson_val *v) {
	return v && yyjson_is_str(v) ? std::string(yyjson_get_str(v), yyjson_get_len(v)) : std::string();
}

struct Doc {
	yyjson_doc *doc;
	explicit Doc(const std::string &body) : doc(yyjson_read(body.data(), body.size(), 0)) {
	}
	~Doc() {
		if (doc) {
			yyjson_doc_free(doc);
		}
	}
	Doc(const Doc &) = delete;
	Doc &operator=(const Doc &) = delete;
	yyjson_val *Get(const char *key) const {
		auto root = doc ? yyjson_doc_get_root(doc) : nullptr;
		return root && yyjson_is_obj(root) ? yyjson_obj_get(root, key) : nullptr;
	}
};

//! RFC 6749 §5.2 and §4.1.2.1: the only codes repeated in a message.
const char *const kKnownErrors[] = {"invalid_request",        "invalid_client", "invalid_grant", "unauthorized_client",
                                    "unsupported_grant_type", "invalid_scope",  "access_denied", "unsupported_response_type",
                                    "server_error",           "temporarily_unavailable"};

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

std::string LoginIdentity(const std::vector<std::string> &parts) {
	std::string text = std::to_string(parts.size()) + "#";
	for (auto &part : parts) {
		text += std::to_string(part.size()) + ":" + part;
	}
	return Sha256Hex(text);
}

std::string TokenIdentity(const IdentityInput &in) {
	std::vector<std::string> parts = {in.provider, in.instance, in.client_id, in.scope, in.client_cert_sha256};
	if (in.provider == "authorization_code") {
		parts.push_back(in.login_id); // the login, not its refresh token: rotations keep the identity
	} else if (in.provider == "jwt_bearer") {
		parts.insert(parts.end(), {Sha256Hex(in.client_secret), in.jwt_subject, in.jwt_key_id, in.private_key_sha256});
	} else {
		parts.push_back(Sha256Hex(in.client_secret));
	}
	return LoginIdentity(parts);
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

TokenAnswer ParseTokenAnswer(const std::string &body) {
	TokenAnswer a;
	Doc doc(body);
	a.access_token = Str(doc.Get("access_token"));
	a.refresh_token = Str(doc.Get("refresh_token"));
	auto e = doc.Get("expires_in");
	if (e && yyjson_is_num(e)) {
		a.expires_in = static_cast<int64_t>(yyjson_get_num(e));
	} else if (e && yyjson_is_str(e)) {
		a.expires_in = std::atoll(yyjson_get_str(e));
	}
	if (a.expires_in <= 0) {
		a.expires_in = 1800;
	}
	return a;
}

std::string OAuthErrorCode(const std::string &body) {
	Doc doc(body);
	auto code = Str(doc.Get("error"));
	for (auto known : kKnownErrors) {
		if (code == known) {
			return code;
		}
	}
	return std::string();
}

std::string DescribeOAuthError(const std::string &code, const std::string &description) {
	bool known = false;
	for (auto k : kKnownErrors) {
		known = known || code == k;
	}
	if (!known) {
		return "an OAuth error"; // an unknown code may carry anything
	}
	// redacted before it is shortened: a server may echo a token
	std::string text = LiveSecrets().Redact(description);
	for (auto &c : text) {
		if (c == '\n' || c == '\r' || c == '\t') {
			c = ' ';
		}
	}
	if (text.size() > 200) {
		text = text.substr(0, 200) + "...";
	}
	return text.empty() ? code : code + ": " + text;
}

std::string DescribeOAuthError(const std::string &body) {
	Doc doc(body);
	return DescribeOAuthError(Str(doc.Get("error")), Str(doc.Get("error_description")));
}

void SecretRegistry::Add(const std::string &secret) {
	if (secret.size() < 6) { // short values would redact ordinary words
		return;
	}
	std::string slashed;
	for (char c : JsonEscaped(secret)) {
		slashed += c == '/' ? std::string("\\/") : std::string(1, c);
	}
	const std::vector<std::string> variants = {secret, UrlEncode(secret), JsonEscaped(secret), slashed};
	std::lock_guard<std::mutex> guard(mutex);
	size_t added = 0;
	for (auto &v : variants) {
		if (std::find(forms.begin(), forms.end(), v) == forms.end()) {
			forms.push_back(v);
			added++;
		}
	}
	if (added) {
		counts.push_back(added);
	}
	while (counts.size() > capacity) {
		for (size_t i = 0; i < counts.front(); i++) {
			forms.pop_front();
		}
		counts.pop_front();
	}
}

std::string SecretRegistry::Redact(std::string text) const {
	std::lock_guard<std::mutex> guard(mutex);
	// longest first: an escaped form contains a prefix of the raw one
	std::vector<const std::string *> sorted;
	for (auto &f : forms) {
		sorted.push_back(&f);
	}
	std::sort(sorted.begin(), sorted.end(), [](const std::string *a, const std::string *b) { return a->size() > b->size(); });
	for (auto f : sorted) {
		for (size_t at = text.find(*f); at != std::string::npos; at = text.find(*f, at + 3)) {
			text.replace(at, f->size(), "***");
		}
	}
	return text;
}

size_t SecretRegistry::Size() const {
	std::lock_guard<std::mutex> guard(mutex);
	return counts.size();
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

Redirect ParseRedirect(const std::string &uri) {
	auto bad = [&]() {
		return std::invalid_argument("REDIRECT_URI must be an http://localhost or http://127.0.0.1 address with a port (got '" + uri +
		                             "')");
	};
	const std::string scheme = "http://";
	if (uri.compare(0, scheme.size(), scheme) != 0 || uri.find_first_of("?#") != std::string::npos) {
		throw bad();
	}
	auto rest = uri.substr(scheme.size());
	auto slash = rest.find('/');
	auto authority = rest.substr(0, slash);
	Redirect r;
	r.path = slash == std::string::npos ? "/" : rest.substr(slash);
	auto colon = authority.rfind(':');
	if (colon == std::string::npos) {
		throw bad();
	}
	r.host = authority.substr(0, colon);
	auto port = authority.substr(colon + 1);
	if ((r.host != "localhost" && r.host != "127.0.0.1") || port.empty() || port.size() > 5 ||
	    port.find_first_not_of("0123456789") != std::string::npos) {
		throw bad();
	}
	r.port = std::stoi(port);
	if (r.port < 1 || r.port > 65535) {
		throw bad();
	}
	return r;
}

std::map<std::string, std::string> RedirectParams(const std::string &url) {
	std::map<std::string, std::string> out;
	auto q = url.find('?');
	if (q == std::string::npos) {
		return out;
	}
	auto query = url.substr(q + 1);
	query = query.substr(0, query.find('#'));
	auto decode = [](const std::string &s) {
		std::string d;
		for (size_t i = 0; i < s.size(); i++) {
			if (s[i] == '+') {
				d += ' ';
			} else if (s[i] == '%' && i + 2 < s.size() && std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
			           std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
				d += static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16));
				i += 2;
			} else {
				d += s[i];
			}
		}
		return d;
	};
	size_t start = 0;
	while (start <= query.size()) {
		auto end = query.find('&', start);
		auto pair = query.substr(start, end == std::string::npos ? std::string::npos : end - start);
		if (!pair.empty()) {
			auto eq = pair.find('=');
			out[decode(pair.substr(0, eq))] = eq == std::string::npos ? std::string() : decode(pair.substr(eq + 1));
		}
		if (end == std::string::npos) {
			break;
		}
		start = end + 1;
	}
	return out;
}

SecretRegistry &LiveSecrets() {
	static SecretRegistry registry;
	return registry;
}

} // namespace servicenow
} // namespace duckdb
