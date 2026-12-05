#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>

#include <memory>
#include <stdexcept>
#include <string>

#include "sn_oauth.hpp"

using namespace duckdb::servicenow;
using Catch::Matchers::ContainsSubstring;

namespace {

//! A fresh 2048-bit RSA key as PEM (private) and the public key as PEM.
struct TestKey {
	std::string private_pem, public_pem;
};

TestKey MakeKey() {
	std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(EVP_RSA_gen(2048), EVP_PKEY_free);
	REQUIRE(key);
	auto to_pem = [&](bool priv) {
		std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new(BIO_s_mem()), BIO_free);
		if (priv) {
			PEM_write_bio_PrivateKey(bio.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr);
		} else {
			PEM_write_bio_PUBKEY(bio.get(), key.get());
		}
		char *data = nullptr;
		auto n = BIO_get_mem_data(bio.get(), &data);
		return std::string(data, static_cast<size_t>(n));
	};
	return {to_pem(true), to_pem(false)};
}

bool Verify(const std::string &public_pem, const std::string &input, const std::string &signature) {
	std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new_mem_buf(public_pem.data(), static_cast<int>(public_pem.size())), BIO_free);
	std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(PEM_read_bio_PUBKEY(bio.get(), nullptr, nullptr, nullptr), EVP_PKEY_free);
	std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
	EVP_DigestVerifyInit(ctx.get(), nullptr, EVP_sha256(), nullptr, key.get());
	return EVP_DigestVerify(ctx.get(), reinterpret_cast<const unsigned char *>(signature.data()), signature.size(),
	                        reinterpret_cast<const unsigned char *>(input.data()), input.size()) == 1;
}

} // namespace

TEST_CASE("base64url: no padding, URL alphabet, round trip", "[oauth]") {
	REQUIRE(Base64Url("") == "");
	REQUIRE(Base64Url("f") == "Zg");
	REQUIRE(Base64Url("fo") == "Zm8");
	REQUIRE(Base64Url("foo") == "Zm9v");
	REQUIRE(Base64Url(std::string("\xfb\xff\xfe", 3)) == "-__-");
	for (auto s : {"", "a", "ab", "abc", "\xff\xfe\xfd\xfc", "{\"alg\":\"RS256\"}"}) {
		REQUIRE(Base64UrlDecode(Base64Url(s)) == s);
	}
	REQUIRE_THROWS(Base64UrlDecode("abcde")); // a length of 1 mod 4 encodes nothing
	REQUIRE_THROWS(Base64UrlDecode("ab+c"));  // the standard alphabet is not base64url
	REQUIRE_THROWS(Base64UrlDecode("ab=="));  // no padding
}

TEST_CASE("login identity: SHA-256 over length-prefixed parts", "[oauth]") {
	auto a = LoginIdentity({"authorization_code", "https://acme.service-now.com", "client", "login-alice", ""});
	auto b = LoginIdentity({"authorization_code", "https://acme.service-now.com", "client", "login-bob", ""});
	REQUIRE(a.size() == 64); // hex
	REQUIRE(a != b);         // two users of one OAuth app never share a token
	REQUIRE(a == LoginIdentity({"authorization_code", "https://acme.service-now.com", "client", "login-alice", ""}));
	// length prefixes: moving a character between parts changes the key
	REQUIRE(LoginIdentity({"ab", "c"}) != LoginIdentity({"a", "bc"}));
	REQUIRE(LoginIdentity({"a", ""}) != LoginIdentity({"a"}));
}

TEST_CASE("JWT assertion: header, claims, RS256 signature, a new jti each time", "[oauth]") {
	auto key = MakeKey();
	JwtRequest req;
	req.client_id = "cid-123";
	req.subject = "svc.duckdb";
	req.key_id = "duckdb-1";
	req.now = 1765000000;
	auto first = MakeAssertion(req, key.private_pem);
	auto second = MakeAssertion(req, key.private_pem);
	REQUIRE(first != second); // jti differs

	auto dot1 = first.find('.'), dot2 = first.rfind('.');
	REQUIRE(dot1 != std::string::npos);
	REQUIRE(dot2 > dot1);
	auto header = Base64UrlDecode(first.substr(0, dot1));
	auto claims = Base64UrlDecode(first.substr(dot1 + 1, dot2 - dot1 - 1));
	auto signature = Base64UrlDecode(first.substr(dot2 + 1));
	REQUIRE(header == "{\"alg\":\"RS256\",\"typ\":\"JWT\",\"kid\":\"duckdb-1\"}");
	REQUIRE_THAT(claims, ContainsSubstring("\"iss\":\"cid-123\""));
	REQUIRE_THAT(claims, ContainsSubstring("\"sub\":\"svc.duckdb\""));
	REQUIRE_THAT(claims, ContainsSubstring("\"aud\":\"cid-123\""));
	REQUIRE_THAT(claims, ContainsSubstring("\"iat\":1764999970")); // 30 s back: a slow local clock is no failure
	REQUIRE_THAT(claims, ContainsSubstring("\"exp\":1765000300")); // 5 minutes
	REQUIRE_THAT(claims, ContainsSubstring("\"jti\":\""));
	REQUIRE(claims.find("nbf") == std::string::npos);
	REQUIRE(Verify(key.public_pem, first.substr(0, dot2), signature));
	REQUIRE_FALSE(Verify(MakeKey().public_pem, first.substr(0, dot2), signature));
}

TEST_CASE("JWT assertion: claims are JSON-escaped; no kid without a key id", "[oauth]") {
	auto key = MakeKey();
	JwtRequest req;
	req.client_id = "c\"1";
	req.subject = "a\\b";
	req.now = 1765000000;
	auto a = MakeAssertion(req, key.private_pem);
	auto dot1 = a.find('.');
	REQUIRE(Base64UrlDecode(a.substr(0, dot1)) == "{\"alg\":\"RS256\",\"typ\":\"JWT\"}");
	auto claims = Base64UrlDecode(a.substr(dot1 + 1, a.rfind('.') - dot1 - 1));
	REQUIRE_THAT(claims, ContainsSubstring("\"iss\":\"c\\\"1\""));
	REQUIRE_THAT(claims, ContainsSubstring("\"sub\":\"a\\\\b\""));
}

TEST_CASE("private keys: an encrypted, broken or non-RSA key is refused with advice", "[oauth]") {
	JwtRequest req;
	req.client_id = "c";
	req.subject = "s";
	REQUIRE_THROWS_WITH(MakeAssertion(req, "not a key"),
	                    ContainsSubstring("is not a PEM private key"));
	auto key = MakeKey();
	REQUIRE_NOTHROW(CheckPrivateKey(key.private_pem));
	REQUIRE_THROWS_WITH(CheckPrivateKey(key.public_pem), ContainsSubstring("is not a PEM private key"));
	REQUIRE_THROWS_WITH(CheckPrivateKey("-----BEGIN ENCRYPTED PRIVATE KEY-----\nAAAA\n-----END ENCRYPTED PRIVATE KEY-----\n"),
	                    ContainsSubstring("is encrypted; decrypt it with: openssl pkey -in <file> -out <file>"));
	std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> ec(EVP_EC_gen("P-256"), EVP_PKEY_free);
	std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new(BIO_s_mem()), BIO_free);
	PEM_write_bio_PrivateKey(bio.get(), ec.get(), nullptr, nullptr, 0, nullptr, nullptr);
	char *data = nullptr;
	auto n = BIO_get_mem_data(bio.get(), &data);
	REQUIRE_THROWS_WITH(CheckPrivateKey(std::string(data, static_cast<size_t>(n))), ContainsSubstring("is not an RSA key"));
}

TEST_CASE("token answers: access token, refresh token, expiry; a missing refresh token stays missing", "[oauth]") {
	auto a = ParseTokenAnswer(R"({"access_token":"AT1","refresh_token":"RT2","scope":"useraccount","token_type":"Bearer","expires_in":1799})");
	REQUIRE(a.access_token == "AT1");
	REQUIRE(a.refresh_token == "RT2");
	REQUIRE(a.expires_in == 1799);
	auto b = ParseTokenAnswer(R"({"access_token":"AT1","expires_in":"1800"})");
	REQUIRE(b.refresh_token.empty());
	REQUIRE(b.expires_in == 1800);
	REQUIRE(ParseTokenAnswer(R"({"access_token":"AT1"})").expires_in == 1800);
	REQUIRE(ParseTokenAnswer("not json").access_token.empty());
}

TEST_CASE("OAuth errors: only known codes, the description bounded, nothing else echoed", "[oauth]") {
	REQUIRE(DescribeOAuthError(R"({"error":"invalid_grant","error_description":"refresh token expired"})") ==
	        "invalid_grant: refresh token expired");
	REQUIRE(DescribeOAuthError(R"({"error":"access_denied"})") == "access_denied");
	REQUIRE(OAuthErrorCode(R"({"error":"invalid_grant"})") == "invalid_grant");
	// an unknown code is not repeated (it may carry anything)
	REQUIRE(DescribeOAuthError(R"({"error":"RT-abc123secret"})") == "an OAuth error");
	REQUIRE(OAuthErrorCode(R"({"error":"RT-abc123secret"})").empty());
	REQUIRE(DescribeOAuthError("<html>login</html>") == "an OAuth error");
	auto long_text = std::string(2000, 'x');
	REQUIRE(DescribeOAuthError("{\"error\":\"invalid_client\",\"error_description\":\"" + long_text + "\"}").size() < 300);
}

TEST_CASE("redaction registry: raw, URL-encoded and JSON-escaped forms, bounded", "[oauth]") {
	SecretRegistry reg(4);
	reg.Add("a+b/c=d\"e");
	auto text = std::string("raw a+b/c=d\"e url a%2Bb%2Fc%3Dd%22e json a+b\\/c=d\\\"e or a+b/c=d\\\"e");
	auto out = reg.Redact(text);
	REQUIRE(out.find("a+b/c=d") == std::string::npos);
	REQUIRE(out.find("a%2Bb") == std::string::npos);
	REQUIRE_THAT(out, ContainsSubstring("raw *** url *** json"));
	reg.Add(""); // never redacts everything
	REQUIRE(reg.Redact("abc") == "abc");
	reg.Add("ab"); // too short to be a secret worth a registry entry
	REQUIRE(reg.Redact("abc") == "abc");
	for (int i = 0; i < 10; i++) {
		reg.Add("secret-number-" + std::to_string(i));
	}
	REQUIRE(reg.Size() <= 4);
	REQUIRE(reg.Redact("x secret-number-9 y") == "x *** y"); // the newest stay
}

TEST_CASE("redirect URIs: loopback http with a port only", "[oauth]") {
	auto r = ParseRedirect("http://localhost:65000/");
	REQUIRE(r.host == "localhost");
	REQUIRE(r.port == 65000);
	REQUIRE(r.path == "/");
	REQUIRE(ParseRedirect("http://127.0.0.1:8080/callback").path == "/callback");
	REQUIRE(ParseRedirect("http://localhost:8080").path == "/");
	for (auto bad : {"https://localhost:1/", "http://example.com:80/", "http://localhost/", "http://localhost:0/", "http://localhost:99999/",
	                 "http://localhost:80x/", "ftp://localhost:1/", "http://localhost:1/a?b=c"}) {
		REQUIRE_THROWS_WITH(ParseRedirect(bad), ContainsSubstring("must be an http://localhost or http://127.0.0.1 address with a port"));
	}
}

TEST_CASE("redirect parameters: the query of the address a browser ended on, decoded", "[oauth]") {
	auto p = RedirectParams("http://localhost:65000/?code=a%2Bb&state=x%3Dy&error_description=The+user+said+no");
	REQUIRE(p["code"] == "a+b");
	REQUIRE(p["state"] == "x=y");
	REQUIRE(p["error_description"] == "The user said no");
	REQUIRE(RedirectParams("http://localhost:65000/").empty());
	REQUIRE(RedirectParams("http://localhost:65000/?code=1#frag")["code"] == "1");
}

namespace {
std::string SelfSigned(const std::string &private_pem) {
	std::unique_ptr<BIO, decltype(&BIO_free)> in(BIO_new_mem_buf(private_pem.data(), static_cast<int>(private_pem.size())), BIO_free);
	std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(PEM_read_bio_PrivateKey(in.get(), nullptr, nullptr, nullptr), EVP_PKEY_free);
	std::unique_ptr<X509, decltype(&X509_free)> cert(X509_new(), X509_free);
	X509_set_version(cert.get(), 2);
	ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 1);
	X509_gmtime_adj(X509_getm_notBefore(cert.get()), 0);
	X509_gmtime_adj(X509_getm_notAfter(cert.get()), 3600);
	X509_set_pubkey(cert.get(), key.get());
	X509_NAME_add_entry_by_txt(X509_get_subject_name(cert.get()), "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char *>("duckdb"), -1, -1, 0);
	X509_set_issuer_name(cert.get(), X509_get_subject_name(cert.get()));
	X509_sign(cert.get(), key.get(), EVP_sha256());
	std::unique_ptr<BIO, decltype(&BIO_free)> out(BIO_new(BIO_s_mem()), BIO_free);
	PEM_write_bio_X509(out.get(), cert.get());
	char *data = nullptr;
	auto n = BIO_get_mem_data(out.get(), &data);
	return std::string(data, static_cast<size_t>(n));
}
} // namespace

TEST_CASE("client certificates: a PEM certificate and the key that belongs to it; its fingerprint", "[oauth]") {
	auto key = MakeKey();
	auto other = MakeKey();
	auto cert = SelfSigned(key.private_pem);
	auto fp = CheckClientCertificate(cert, key.private_pem);
	REQUIRE(fp.size() == 64);
	REQUIRE(fp == CheckClientCertificate(cert, key.private_pem));
	REQUIRE_THROWS_WITH(CheckClientCertificate(cert, other.private_pem), ContainsSubstring("CLIENT_KEY_PATH does not belong to CLIENT_CERT_PATH"));
	REQUIRE_THROWS_WITH(CheckClientCertificate("junk", key.private_pem), ContainsSubstring("CLIENT_CERT_PATH is not a PEM certificate"));
	REQUIRE_THROWS_WITH(CheckClientCertificate(cert, "junk"), ContainsSubstring("CLIENT_KEY_PATH is not a PEM private key"));
}

TEST_CASE("OAuth errors from a redirect: code and description as they come, no JSON involved", "[oauth]") {
	REQUIRE(DescribeOAuthError("access_denied", "The user said \"no\" \\ twice\nreally") ==
	        "access_denied: The user said \"no\" \\ twice really");
	REQUIRE(DescribeOAuthError("access_denied\",\"error\":\"x", "") == "an OAuth error");
	REQUIRE(DescribeOAuthError("invalid_scope", "") == "invalid_scope");
}

TEST_CASE("OAuth errors: a description that echoes a live secret is redacted", "[oauth]") {
	LiveSecrets().Add("rt-1234567890-secret");
	REQUIRE(DescribeOAuthError(R"({"error":"invalid_grant","error_description":"Rejected refresh_token=rt-1234567890-secret"})") ==
	        "invalid_grant: Rejected refresh_token=***");
	REQUIRE(DescribeOAuthError("invalid_grant", "token rt-1234567890-secret is old") == "invalid_grant: token *** is old");
}

TEST_CASE("token identity: one function for lookup and seeding; mTLS and the login matter, the refresh token does not", "[oauth]") {
	IdentityInput code;
	code.provider = "authorization_code";
	code.instance = "https://acme.service-now.com";
	code.client_id = "c";
	code.login_id = "L1";
	auto key = TokenIdentity(code);
	REQUIRE(key == TokenIdentity(code));
	auto other = code;
	other.login_id = "L2";
	REQUIRE(TokenIdentity(other) != key); // another login, another user maybe
	auto mtls = code;
	mtls.client_cert_sha256 = "ab";
	REQUIRE(TokenIdentity(mtls) != key);
	IdentityInput jwt;
	jwt.provider = "jwt_bearer";
	jwt.instance = code.instance;
	jwt.client_id = "c";
	jwt.jwt_subject = "svc";
	jwt.private_key_sha256 = "k1";
	auto jwt2 = jwt;
	jwt2.private_key_sha256 = "k2";
	REQUIRE(TokenIdentity(jwt) != TokenIdentity(jwt2));
	IdentityInput cc;
	cc.provider = "client_credentials";
	cc.instance = code.instance;
	cc.client_id = "c";
	cc.client_secret = "s1";
	auto cc2 = cc;
	cc2.client_secret = "s2";
	REQUIRE(TokenIdentity(cc) != TokenIdentity(cc2));
	REQUIRE(TokenIdentity(cc).find("s1") == std::string::npos);
}
