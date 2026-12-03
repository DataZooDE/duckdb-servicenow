#pragma once
#include "duckdb.hpp"
#include "sn_url.hpp"

namespace duckdb {
class ExtensionLoader;
namespace servicenow {

enum class AuthKind { BASIC, OAUTH_CLIENT_CREDENTIALS };

struct Credentials {
	string secret_name;
	string instance; // as stored (normalised); re-validated per use against the loopback setting
	AuthKind kind = AuthKind::BASIC;
	string username;
	string password;
	string client_id;
	string client_secret;
	string oauth_scope;
};

void RegisterSecrets(ExtensionLoader &loader);
void RegisterSettings(ExtensionLoader &loader);

//! Look a `TYPE servicenow` secret up by name. Throws InvalidInputException if missing.
Credentials ResolveCredentials(ClientContext &context, const string &secret_name);

//! The instance URL of the credentials, validated against `servicenow_allow_insecure_loopback`.
InstanceUrl ResolveInstance(ClientContext &context, const Credentials &creds);

bool AllowInsecureLoopback(ClientContext &context);

} // namespace servicenow
} // namespace duckdb
