#pragma once
#include "duckdb.hpp"
#include "sn_url.hpp"

namespace duckdb {
class ExtensionLoader;
namespace servicenow {

enum class AuthKind { BASIC, OAUTH_CLIENT_CREDENTIALS, OAUTH_AUTHORIZATION_CODE, OAUTH_JWT_BEARER };

struct Credentials {
	string secret_name;
	string instance; // as stored (normalised); re-validated per use against the loopback setting
	AuthKind kind = AuthKind::BASIC;
	string username;
	string password;
	string client_id;
	string client_secret;
	string oauth_scope;
	// oauth_jwt_bearer
	string jwt_subject;
	string jwt_key_id;
	string private_key_path; // absolute; read through DuckDB's file system when a token is needed, never kept
	string private_key_sha256; // of the key at CREATE SECRET: part of the token identity
	// oauth_authorization_code
	string redirect_uri;
	string refresh_token; // as stored; the live one is in the token state (sn_http.cpp)
	string login_id;      // random, not secret: names the login across refresh-token rotations
	string login_user;    // the user_name the instance reported at the login (empty: not readable)
	// mTLS, with any provider: presented on every connection to the instance
	string client_cert_path;
	string client_key_path;
	string client_cert_sha256; // checked at CREATE SECRET
};

//! A key or certificate file read through DuckDB's file system (so enable_external_access and allowed paths apply).
//! Throws InvalidInputException naming the option.
string ReadCredentialFile(ClientContext &context, const string &option, const string &path);

//! Writes a login into its secret through the secret manager, with the secret's own storage (memory or disk). Returns the
//! storage ("memory", "local_file"). Throws when the secret is gone or cannot be written.
//! statement_ended (a rotation written back): only if the secret still holds the login login_id; else nothing is written and
//! the result is empty (a newer login or a replaced secret wins).
string PersistLogin(ClientContext &context, const string &secret_name, const string &refresh_token, const string &login_id,
                    bool statement_ended = false, const string *login_user = nullptr);

//! Who a mirror belongs to: the user name (basic), the client id (client credentials), the JWT subject, or the user of the
//! login (authorization code; its login id when the instance did not say).
string Principal(const Credentials &creds);

void RegisterSecrets(ExtensionLoader &loader);
void RegisterSettings(ExtensionLoader &loader);

//! Look a `TYPE servicenow` secret up by name. Throws InvalidInputException if missing.
Credentials ResolveCredentials(ClientContext &context, const string &secret_name);

//! The path to ATTACH an instance with, in advice: its host without the scheme (DuckDB 1.5 hands http(s):// paths to
//! httpfs), as in ATTACH 'acme.service-now.com'.
string AttachPath(const string &instance_base);

//! Whether an ATTACH path names the instance `instance_base`. A path without a scheme names a host and port.
bool PathNamesInstance(const string &path, const string &path_base, const string &instance_base);

//! The one servicenow secret for an ATTACH path (`ATTACH 'acme.service-now.com'` without SECRET): it logs in to that
//! instance and its scope covers it. None or several are an error naming the fix.
string SecretForInstance(ClientContext &context, const string &path, const string &instance_base, const string &catalog);

//! The instance URL of the credentials, validated against `servicenow_allow_insecure_loopback`.
InstanceUrl ResolveInstance(ClientContext &context, const Credentials &creds);

bool AllowInsecureLoopback(ClientContext &context);

} // namespace servicenow
} // namespace duckdb
