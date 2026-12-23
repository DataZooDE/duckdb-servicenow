// OAuth helpers without DuckDB that datazoo-oauth2 does not have: JWT bearer assertions, checks of what a secret names, login
// identities (docs/design/logins.md).
#pragma once

#include <cstdint>
#include <string>

namespace duckdb {
namespace servicenow {

std::string Base64Url(const std::string &bytes);
std::string Base64UrlDecode(const std::string &text);

//! What a token belongs to (docs/design/logins.md): the key of its state. A hash, in which two parts never run into each other.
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

//! Checks a client certificate and its key for mTLS (PEM, the key belongs to the certificate); returns the certificate's
//! SHA-256 fingerprint (hex). Throws std::invalid_argument naming CLIENT_CERT_PATH or CLIENT_KEY_PATH.
std::string CheckClientCertificate(const std::string &cert_pem, const std::string &key_pem);

//! A redirect URI the extension can listen on: http, localhost or 127.0.0.1, an explicit port, a path without a query. Throws
//! std::invalid_argument for anything else.
void CheckRedirect(const std::string &uri);

} // namespace servicenow
} // namespace duckdb
