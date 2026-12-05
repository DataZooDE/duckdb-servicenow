// OAuth helpers without DuckDB: login identities, JWT bearer assertions, token answers, OAuth errors and the redaction registry
// (docs/design/phase-11-logins.md §1.2, §2.1, §3).
#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace duckdb {
namespace servicenow {

std::string Base64Url(const std::string &bytes);
std::string Base64UrlDecode(const std::string &text);

//! SHA-256 (hex) over length-prefixed parts: the key of a token state. Two parts can never run into each other.
std::string LoginIdentity(const std::vector<std::string> &parts);

//! What a token belongs to (docs/design/phase-11-logins.md §2.1). Secrets enter only as their SHA-256.
struct IdentityInput {
	std::string provider; // client_credentials | authorization_code | jwt_bearer
	std::string instance, client_id, client_secret, scope;
	std::string login_id;                       // authorization_code
	std::string jwt_subject, jwt_key_id, private_key_sha256; // jwt_bearer
	std::string client_cert_sha256;             // mTLS, any provider
};
std::string TokenIdentity(const IdentityInput &in);

//! SHA-256 (hex) of any bytes, e.g. a key or certificate file, or a client secret.
std::string Sha256Hex(const std::string &bytes);

struct JwtRequest {
	std::string client_id; // iss and aud
	std::string subject;   // sub: a user's user_name
	std::string key_id;    // kid of the header; none when empty
	int64_t now = 0;       // seconds since the epoch; 0: the clock
	int64_t lifetime = 300;
};

//! A signed RS256 assertion with a random jti; a new one for every call.
std::string MakeAssertion(const JwtRequest &req, const std::string &private_pem);

//! Throws std::invalid_argument with advice unless the PEM is an unencrypted RSA private key.
void CheckPrivateKey(const std::string &private_pem);

struct TokenAnswer {
	std::string access_token;
	std::string refresh_token; // empty: the answer had none (keep the old one)
	int64_t expires_in = 1800;
};
TokenAnswer ParseTokenAnswer(const std::string &body);

//! "code: description" for a known OAuth error code, "an OAuth error" for anything else; never the raw body.
std::string DescribeOAuthError(const std::string &body);
//! The same for a code and description that arrived as redirect parameters.
std::string DescribeOAuthError(const std::string &code, const std::string &description);
//! The known OAuth error code of an answer, or empty.
std::string OAuthErrorCode(const std::string &body);

//! Live secret strings (tokens, codes, assertions, client secrets), removed from any text in raw, URL-encoded and JSON-escaped form.
//! Bounded: the oldest entries go first. Thread-safe.
class SecretRegistry {
public:
	explicit SecretRegistry(size_t capacity = 512) : capacity(capacity) {
	}
	void Add(const std::string &secret);
	std::string Redact(std::string text) const;
	size_t Size() const;

private:
	size_t capacity;
	mutable std::mutex mutex;
	std::deque<std::string> forms; // every form of every secret, newest last
	std::deque<size_t> counts;     // forms per secret, to drop whole secrets
};

//! Checks a client certificate and its key for mTLS (PEM, the key belongs to the certificate); returns the certificate's
//! SHA-256 fingerprint (hex). Throws std::invalid_argument naming CLIENT_CERT_PATH or CLIENT_KEY_PATH.
std::string CheckClientCertificate(const std::string &cert_pem, const std::string &key_pem);

//! A redirect URI the extension can listen on: http, localhost or 127.0.0.1, an explicit port, a path without a query.
struct Redirect {
	std::string host;
	int port = 0;
	std::string path;
};
//! Throws std::invalid_argument.
Redirect ParseRedirect(const std::string &uri);

//! The decoded query parameters of a URL (a redirect a browser ended on).
std::map<std::string, std::string> RedirectParams(const std::string &url);

//! The registry of this process.
SecretRegistry &LiveSecrets();

} // namespace servicenow
} // namespace duckdb
