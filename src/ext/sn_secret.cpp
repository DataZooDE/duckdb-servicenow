#include "sn_secret.hpp"
#include "sn_oauth.hpp"
#include "sn_write.hpp"

#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/secret/secret.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "duckdb_compat.hpp"

#include <algorithm>
#include <stdexcept>

namespace duckdb {
namespace servicenow {

static constexpr const char *SECRET_TYPE = "servicenow";

static string Opt(CreateSecretInput &input, const char *key) {
	auto it = input.options.find(key);
	if (it == input.options.end() || it->second.IsNull()) {
		return "";
	}
	return it->second.ToString();
}

static unique_ptr<KeyValueSecret> NewSecret(CreateSecretInput &input) {
	auto instance = Opt(input, "instance");
	if (instance.empty()) {
		throw InvalidInputException("servicenow: INSTANCE is required");
	}
	InstanceUrl url;
	try {
		// loopback http is accepted here and re-checked against the setting at use time
		url = ParseInstance(instance, true);
	} catch (std::invalid_argument &e) {
		throw InvalidInputException(e.what());
	}
	// without a SCOPE of its own, a secret is for its instance: ATTACH '<instance>' finds it there
	auto scope = input.scope.empty() ? vector<string> {url.base} : input.scope;
	auto result = make_uniq<KeyValueSecret>(scope, input.type, input.provider, input.name);
	result->secret_map["instance"] = Value(url.base);
	return result;
}

static void Require(CreateSecretInput &input, const char *key, const char *label) {
	if (Opt(input, key).empty()) {
		// concatenated, not %s: DuckDB 2.0 quotes formatted string arguments
		throw InvalidInputException(string("servicenow: ") + label + " is required for provider " + input.provider);
	}
}

//! CLIENT_CERT_PATH and CLIENT_KEY_PATH: both or neither, read through DuckDB's file system, the key belonging to the
//! certificate. Stores the paths and the certificate's fingerprint, never the files.
static void AddClientCertificate(ClientContext &context, CreateSecretInput &input, KeyValueSecret &result) {
	const auto cert = Opt(input, "client_cert_path"), key = Opt(input, "client_key_path");
	if (cert.empty() && key.empty()) {
		return;
	}
	if (cert.empty() || key.empty()) {
		throw InvalidInputException("servicenow: CLIENT_CERT_PATH and CLIENT_KEY_PATH go together (the client certificate and its key)");
	}
	string fingerprint;
	try {
		fingerprint = CheckClientCertificate(ReadCredentialFile(context, "CLIENT_CERT_PATH", cert),
		                                     ReadCredentialFile(context, "CLIENT_KEY_PATH", key));
	} catch (std::invalid_argument &e) {
		throw InvalidInputException(string("servicenow: ") + e.what());
	}
	result.secret_map["client_cert_path"] = Value(cert);
	result.secret_map["client_key_path"] = Value(key);
	result.secret_map["client_cert_sha256"] = Value(fingerprint);
}

static unique_ptr<BaseSecret> CreateBasic(ClientContext &context, CreateSecretInput &input) {
	Require(input, "username", "USERNAME");
	Require(input, "password", "PASSWORD");
	auto result = NewSecret(input);
	result->secret_map["username"] = Value(Opt(input, "username"));
	result->secret_map["password"] = Value(Opt(input, "password"));
	result->redact_keys.insert("password");
	AddClientCertificate(context, input, *result);
	return std::move(result);
}

static unique_ptr<BaseSecret> CreateClientCredentials(ClientContext &context, CreateSecretInput &input) {
	Require(input, "client_id", "CLIENT_ID");
	Require(input, "client_secret", "CLIENT_SECRET");
	auto result = NewSecret(input);
	result->secret_map["client_id"] = Value(Opt(input, "client_id"));
	result->secret_map["client_secret"] = Value(Opt(input, "client_secret"));
	auto scope = Opt(input, "oauth_scope");
	if (!scope.empty()) {
		result->secret_map["oauth_scope"] = Value(scope);
	}
	result->redact_keys.insert("client_secret");
	AddClientCertificate(context, input, *result);
	return std::move(result);
}

string ReadCredentialFile(ClientContext &context, const string &option, const string &path) {
	if (path.empty() || !(path[0] == '/' || (path.size() > 2 && path[1] == ':' && (path[2] == '\\' || path[2] == '/')))) {
		throw InvalidInputException("servicenow: " + option + " must be an absolute path (got '" + path + "')");
	}
	try {
		auto &fs = FileSystem::GetFileSystem(context);
		auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
		auto size = handle->GetFileSize();
		if (size > 1024 * 1024) {
			throw InvalidInputException("the file is larger than 1 MB");
		}
		string data(static_cast<size_t>(size), '\0');
		handle->Read(&data[0], static_cast<idx_t>(size));
		return data;
	} catch (std::exception &e) {
		ErrorData error(e);
		throw InvalidInputException("servicenow: cannot read " + option + " '" + path + "': " + error.RawMessage());
	}
}

static unique_ptr<BaseSecret> CreateJwtBearer(ClientContext &context, CreateSecretInput &input) {
	Require(input, "client_id", "CLIENT_ID");
	if (Opt(input, "client_secret").empty()) { // measured (A-22): without it the instance answers access_denied
		throw InvalidInputException("servicenow: CLIENT_SECRET is required for provider oauth_jwt_bearer (the client secret of the "
		                            "JWT application; ServiceNow's JWT grant needs it with the assertion)");
	}
	if (Opt(input, "jwt_subject").empty()) {
		throw InvalidInputException(
		    "servicenow: JWT_SUBJECT is required for provider oauth_jwt_bearer (the user_name of the user the tokens act as)");
	}
	Require(input, "private_key_path", "PRIVATE_KEY_PATH");
	const auto path = Opt(input, "private_key_path");
	const auto pem = ReadCredentialFile(context, "PRIVATE_KEY_PATH", path);
	try {
		CheckPrivateKey(pem);
	} catch (std::invalid_argument &e) {
		throw InvalidInputException("servicenow: PRIVATE_KEY_PATH '" + path + "': " + e.what());
	}
	auto result = NewSecret(input);
	result->secret_map["private_key_sha256"] = Value(Sha256Hex(pem)); // the token identity, without reading the key per request
	for (auto key : {"client_id", "client_secret", "oauth_scope", "jwt_subject", "jwt_key_id", "private_key_path"}) {
		auto v = Opt(input, key);
		if (!v.empty()) {
			result->secret_map[key] = Value(v);
		}
	}
	result->redact_keys.insert("client_secret");
	AddClientCertificate(context, input, *result);
	return std::move(result);
}

static unique_ptr<BaseSecret> CreateAuthorizationCode(ClientContext &context, CreateSecretInput &input) {
	Require(input, "client_id", "CLIENT_ID");
	auto redirect = Opt(input, "redirect_uri");
	if (redirect.empty()) {
		redirect = "http://localhost:65000/";
	}
	try {
		ParseRedirect(redirect);
	} catch (std::invalid_argument &e) {
		throw InvalidInputException(string("servicenow: ") + e.what());
	}
	auto result = NewSecret(input);
	for (auto key : {"client_id", "client_secret", "oauth_scope"}) {
		auto v = Opt(input, key);
		if (!v.empty()) {
			result->secret_map[key] = Value(v);
		}
	}
	result->secret_map["redirect_uri"] = Value(redirect);
	result->redact_keys.insert("client_secret");
	result->redact_keys.insert("refresh_token"); // login_id is random and names the login, it is no secret
	AddClientCertificate(context, input, *result);
	return std::move(result);
}

string PersistLogin(ClientContext &context, const string &secret_name, const string &refresh_token, const string &login_id,
                    bool statement_ended, const string *login_user) {
	if (statement_ended) {
		// After a statement (rotations are written back then) its transaction is over: a write under it never becomes visible
		// (DuckDB 2.0), and one under the system transaction conflicts (1.5). A transaction of its own on an internal
		// connection works on both.
		Connection con(*context.db);
		con.BeginTransaction();
		try {
			auto current = ResolveCredentials(*con.context, secret_name);
			if (current.kind != AuthKind::OAUTH_AUTHORIZATION_CODE || current.login_id != login_id) {
				con.Rollback();
				return string(); // a newer login, or the secret was replaced: never write an older login's token into it
			}
			auto stored = PersistLogin(*con.context, secret_name, refresh_token, login_id, false, login_user);
			con.Commit();
			return stored;
		} catch (...) {
			try {
				con.Rollback();
			} catch (...) {
			}
			throw;
		}
	}
	auto &manager = SecretManager::Get(context);
	auto transaction = CatalogTransaction::GetSystemCatalogTransaction(context);
	auto entry = manager.GetSecretByName(transaction, secret_name);
	if (!entry || !entry->secret || entry->secret->GetType() != SECRET_TYPE) {
		throw InvalidInputException("servicenow: no secret named '" + secret_name + "' of TYPE servicenow");
	}
	auto &kv = dynamic_cast<const KeyValueSecret &>(*entry->secret);
	auto updated = make_uniq<KeyValueSecret>(kv);
	updated->secret_map["refresh_token"] = Value(refresh_token);
	updated->secret_map["login_id"] = Value(login_id);
	if (login_user) {
		updated->secret_map["login_user"] = Value(*login_user);
	}
	updated->redact_keys.insert("refresh_token");
	// the same storage and persistence: a temporary secret never lands on disk, a persistent one stays there
	const auto persist = entry->persist_type;
	const string storage = entry->storage_mode;
	manager.RegisterSecret(transaction, std::move(updated), OnCreateConflict::REPLACE_ON_CONFLICT, persist, storage);
	return storage;
}

void RegisterSecrets(ExtensionLoader &loader) {
	SecretType type;
	type.name = SECRET_TYPE;
	type.deserializer = KeyValueSecret::Deserialize<KeyValueSecret>;
	type.default_provider = "basic";
	loader.RegisterSecretType(type);

	CreateSecretFunction basic = {SECRET_TYPE, "basic", CreateBasic, {}};
	basic.named_parameters["instance"] = LogicalType::VARCHAR;
	basic.named_parameters["username"] = LogicalType::VARCHAR;
	basic.named_parameters["password"] = LogicalType::VARCHAR;
	basic.named_parameters["client_cert_path"] = LogicalType::VARCHAR;
	basic.named_parameters["client_key_path"] = LogicalType::VARCHAR;
	loader.RegisterFunction(basic);

	CreateSecretFunction cc = {SECRET_TYPE, "oauth_client_credentials", CreateClientCredentials, {}};
	cc.named_parameters["instance"] = LogicalType::VARCHAR;
	cc.named_parameters["client_id"] = LogicalType::VARCHAR;
	cc.named_parameters["client_secret"] = LogicalType::VARCHAR;
	// never `scope`: DuckDB reserves SCOPE for the secret's path scope
	cc.named_parameters["oauth_scope"] = LogicalType::VARCHAR;
	cc.named_parameters["client_cert_path"] = LogicalType::VARCHAR;
	cc.named_parameters["client_key_path"] = LogicalType::VARCHAR;
	loader.RegisterFunction(cc);

	CreateSecretFunction jwt = {SECRET_TYPE, "oauth_jwt_bearer", CreateJwtBearer, {}};
	for (auto key : {"instance", "client_id", "client_secret", "oauth_scope", "jwt_subject", "jwt_key_id", "private_key_path",
	                 "client_cert_path", "client_key_path"}) {
		jwt.named_parameters[key] = LogicalType::VARCHAR;
	}
	loader.RegisterFunction(jwt);

	CreateSecretFunction code = {SECRET_TYPE, "oauth_authorization_code", CreateAuthorizationCode, {}};
	for (auto key : {"instance", "client_id", "client_secret", "oauth_scope", "redirect_uri", "client_cert_path", "client_key_path"}) {
		code.named_parameters[key] = LogicalType::VARCHAR;
	}
	loader.RegisterFunction(code);
}

static void BrowserCommandIsGlobal(ClientContext &, SetScope scope, Value &v) {
	if (scope != SetScope::GLOBAL) {
		throw InvalidInputException("servicenow_login_browser_command starts a program, so it is set for the whole database only: "
		                            "SET GLOBAL servicenow_login_browser_command = '/absolute/path'");
	}
	const auto path = v.IsNull() ? string() : v.ToString();
	if (!path.empty() && path[0] != '/' && !(path.size() > 2 && path[1] == ':')) {
		throw InvalidInputException("servicenow_login_browser_command must be an absolute path (got '" + path + "')");
	}
}

static void PageSizeIsPositive(ClientContext &, SetScope, Value &v) {
	if (!v.IsNull() && IntegerValue::Get(v) < 1) {
		throw InvalidInputException("servicenow_page_size must be at least 1, got " + v.ToString());
	}
}

static void StreamsInRange(ClientContext &, SetScope, Value &v) {
	if (v.IsNull() || IntegerValue::Get(v) < 1 || IntegerValue::Get(v) > 32) {
		throw InvalidInputException("servicenow_max_streams must be between 1 and 32; RESET servicenow_max_streams restores the "
		                            "default (2)");
	}
}

static void ThresholdIsNotNegative(ClientContext &, SetScope, Value &v) {
	if (!v.IsNull() && BigIntValue::Get(v) < 0) {
		throw InvalidInputException("servicenow_partition_threshold must be 0 or more, got " + v.ToString());
	}
}

static void TtlIsNotNegative(ClientContext &, SetScope, Value &v) {
	if (!v.IsNull() && BigIntValue::Get(v) < 0) {
		throw InvalidInputException("servicenow_metadata_ttl must be 0 (always reload) or more seconds, got " +
		                            v.ToString());
	}
}

void RegisterSettings(ExtensionLoader &loader) {
	auto &config = loader.GetDatabaseInstance().config;
	config.AddExtensionOption("servicenow_allow_insecure_loopback",
	                          "Allow http:// instance URLs on 127.0.0.1/localhost (test mocks only).",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(false));
	config.AddExtensionOption("servicenow_max_retries",
	                          "How often a read is repeated after 429, 502, 503, 504 or a dropped connection, and a write after 429 (it did not "
	                          "run); at COMMIT, how often a change that ServiceNow did not run is sent again. An authorization code is never "
	                          "sent twice, a refresh token only after a 429.", LogicalType::INTEGER,
	                          Value::INTEGER(5));
	config.AddExtensionOption("servicenow_max_attachment_bytes",
	                          "servicenow_attachment_content: the largest attachment read, in bytes; a larger one is an error before it is "
	                          "downloaded.", LogicalType::BIGINT, Value::BIGINT(64LL << 20));
	config.AddExtensionOption("servicenow_check_reference_values",
	                          "Refuse ref.value = '<text with a space>': a reference's value is a sys_id, so such a filter matches "
	                          "nothing (ref.display compares the name). false for a reference field keyed by another field.",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(true));
	config.AddExtensionOption("servicenow_login_browser_command",
	                          "servicenow_login: a program that opens the authorization URL (its only argument) instead of the default "
	                          "browser; an absolute path, set with SET GLOBAL. Empty: the default browser.",
	                          LogicalType::VARCHAR, Value(""), BrowserCommandIsGlobal);
	config.AddExtensionOption("servicenow_login_timeout",
	                          "servicenow_login: seconds to wait for the browser's redirect.", LogicalType::INTEGER,
	                          Value::INTEGER(300));
	config.AddExtensionOption("servicenow_ca_cert_file",
	                          "CA bundle for TLS verification (default: SSL_CERT_FILE, else the system store).",
	                          LogicalType::VARCHAR, Value(""));
	config.AddExtensionOption("servicenow_page_size",
	                          "Rows per Table API page (sysparm_limit) for scans. NULL: 200 to 10000, the fewer columns a query reads the "
	                          "more. A page the instance does not manage in time is halved.",
	                          LogicalType::INTEGER, Value(LogicalType::INTEGER), PageSizeIsPositive);
	config.AddExtensionOption("servicenow_max_streams",
	                          "Requests at a time when a large table is read (1 to 32). Fewer are used when the instance throttles or "
	                          "slows down. 1: one after the other, in sys_id order.",
	                          LogicalType::INTEGER, Value::INTEGER(2), StreamsInRange);
	config.AddExtensionOption("servicenow_partition_threshold",
	                          "Use several requests at a time (servicenow_max_streams) only if more than this many rows are estimated to "
	                          "remain after the first page. NULL: if more than three pages and about four seconds of reading "
	                          "remain. 0: whenever rows remain.",
	                          LogicalType::BIGINT, Value(LogicalType::BIGINT), ThresholdIsNotNegative);
	config.AddExtensionOption("servicenow_metadata_ttl",
	                          "Seconds before an attached table's columns are read from the instance again "
	                          "(0: for every statement; servicenow_refresh_metadata() does it at once).",
	                          LogicalType::BIGINT, Value::BIGINT(3600), TtlIsNotNegative);
	config.AddExtensionOption("servicenow_aggregate_pushdown",
	                          "Let the instance compute count(*), sum, min and max of integers, and min and max of date-times, instead of reading the "
	                          "records. Much faster, but it also counts records that row-level rules hide from you.",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(false));
	RegisterWriteSettings(config);
	config.AddExtensionOption("servicenow_pushdown",
	                          "Send WHERE conditions to the instance where that cannot lose rows; DuckDB re-checks them where "
	                          "needed. false: read all rows and filter in DuckDB.",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(true));
}

static string Field(const KeyValueSecret &kv, const char *key) {
	Value v;
	if (kv.TryGetValue(key, v) && !v.IsNull()) {
		return v.ToString();
	}
	return "";
}

//! What follows the scheme: host and port.
static string Authority(const string &base) {
	auto at = base.find("://");
	return at == string::npos ? base : base.substr(at + 3);
}

string AttachPath(const string &instance_base) {
	return Authority(instance_base);
}

bool PathNamesInstance(const string &path, const string &path_base, const string &instance_base) {
	// without a scheme the path names a host (DuckDB 1.5 hands http(s):// paths to httpfs): its scheme is the secret's
	return path.find("://") == string::npos ? Authority(path_base) == Authority(instance_base) : path_base == instance_base;
}

string SecretForInstance(ClientContext &context, const string &path, const string &instance_base, const string &catalog) {
	auto &manager = SecretManager::Get(context);
	auto transaction = CatalogTransaction::GetSystemCatalogTransaction(context);
	int64_t best = NumericLimits<int64_t>::Minimum();
	vector<string> names;
	for (auto &entry : manager.AllSecrets(transaction)) {
		if (!entry.secret || entry.secret->GetType() != SECRET_TYPE) {
			continue;
		}
		auto *kv = dynamic_cast<const KeyValueSecret *>(entry.secret.get());
		const auto own = kv ? Field(*kv, "instance") : string();
		// it is for this instance (credentials never go to another one), and its scope covers it
		if (!kv || !PathNamesInstance(path, instance_base, own)) {
			continue;
		}
		auto score = entry.secret->MatchScore(own);
		if (score == NumericLimits<int64_t>::Minimum()) {
			continue;
		}
		if (score > best) {
			best = score;
			names.clear();
		}
		if (score == best) {
			names.push_back(duckdb_compat::Str(entry.secret->GetName()));
		}
	}
	std::sort(names.begin(), names.end());
	names.erase(std::unique(names.begin(), names.end()), names.end());
	if (names.empty()) {
		throw BinderException("no ServiceNow secret for " + path + ". Create one: CREATE SECRET (TYPE servicenow, INSTANCE '" +
		                      instance_base + "', USERNAME '...', PASSWORD '...')");
	}
	if (names.size() > 1) {
		string list;
		for (auto &n : names) {
			list += (list.empty() ? "" : ", ") + n;
		}
		throw BinderException("several ServiceNow secrets for " + path + ": " + list + ". Name one: ATTACH '" + path + "' AS " + catalog +
		                      " (TYPE servicenow, SECRET " + names[0] + ")");
	}
	return names[0];
}

Credentials ResolveCredentials(ClientContext &context, const string &secret_name) {
	auto &manager = SecretManager::Get(context);
	auto transaction = CatalogTransaction::GetSystemCatalogTransaction(context);
	auto entry = manager.GetSecretByName(transaction, secret_name);
	if (!entry || !entry->secret || entry->secret->GetType() != SECRET_TYPE) {
		throw InvalidInputException("servicenow: no secret named '" + secret_name + "' of TYPE servicenow");
	}
	auto &kv = dynamic_cast<const KeyValueSecret &>(*entry->secret);
	Credentials c;
	c.secret_name = secret_name;
	c.instance = Field(kv, "instance");
	if (kv.GetProvider() == "oauth_client_credentials") {
		c.kind = AuthKind::OAUTH_CLIENT_CREDENTIALS;
	} else if (kv.GetProvider() == "oauth_jwt_bearer") {
		c.kind = AuthKind::OAUTH_JWT_BEARER;
	} else if (kv.GetProvider() == "oauth_authorization_code") {
		c.kind = AuthKind::OAUTH_AUTHORIZATION_CODE;
	}
	c.jwt_subject = Field(kv, "jwt_subject");
	c.jwt_key_id = Field(kv, "jwt_key_id");
	c.private_key_path = Field(kv, "private_key_path");
	c.private_key_sha256 = Field(kv, "private_key_sha256");
	c.redirect_uri = Field(kv, "redirect_uri");
	c.refresh_token = Field(kv, "refresh_token");
	c.login_id = Field(kv, "login_id");
	c.login_user = Field(kv, "login_user");
	c.client_cert_path = Field(kv, "client_cert_path");
	c.client_key_path = Field(kv, "client_key_path");
	c.client_cert_sha256 = Field(kv, "client_cert_sha256");
	c.username = Field(kv, "username");
	c.password = Field(kv, "password");
	c.client_id = Field(kv, "client_id");
	c.client_secret = Field(kv, "client_secret");
	c.oauth_scope = Field(kv, "oauth_scope");
	return c;
}

string Principal(const Credentials &creds) {
	switch (creds.kind) {
	case AuthKind::OAUTH_CLIENT_CREDENTIALS:
		return creds.client_id;
	case AuthKind::OAUTH_JWT_BEARER:
		return creds.jwt_subject;
	case AuthKind::OAUTH_AUTHORIZATION_CODE:
		return creds.login_user.empty() ? "the login " + creds.login_id : creds.login_user;
	default:
		return creds.username;
	}
}

bool AllowInsecureLoopback(ClientContext &context) {
	Value v;
	if (duckdb_compat::TryGetContextSetting(context, "servicenow_allow_insecure_loopback", v) && !v.IsNull()) {
		return BooleanValue::Get(v);
	}
	return false;
}

InstanceUrl ResolveInstance(ClientContext &context, const Credentials &creds) {
	try {
		return ParseInstance(creds.instance, AllowInsecureLoopback(context));
	} catch (std::invalid_argument &e) {
		throw InvalidInputException(e.what());
	}
}

} // namespace servicenow
} // namespace duckdb
