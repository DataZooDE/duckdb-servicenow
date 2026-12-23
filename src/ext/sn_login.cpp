// servicenow_login: PKCE, state, the authorization URL and the loopback listener come from datazoo-oauth2 (docs/design/logins.md).
#include "sn_login.hpp"

#include "sn_functions.hpp"
#include "sn_http.hpp"
#include "sn_oauth.hpp"
#include "sn_secret.hpp"
#include "sn_token.hpp"

#include "datazoo/oauth2/loopback.hpp"
#include "datazoo/oauth2/oauth2_browser.hpp"
#include "duckdb/common/printer.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb_compat.hpp"

#include <openssl/rand.h>

#include <chrono>
#include <mutex>
#include <thread>
#include <unordered_map>

#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace duckdb {
namespace servicenow {

namespace {

constexpr const char *kLogin = "servicenow_login";

[[noreturn]] void LoginError(const string &text) {
	throw InvalidInputException("%s: %s", kLogin, text);
}

string SqlText(const string &name) {
	string out = "'";
	for (char c : name) {
		out += c == '\'' ? string("''") : string(1, c);
	}
	return out + "'";
}

//! A login waiting for a pasted redirect (open_browser := false), per secret.
struct Pending {
	string instance, client_id;
	oauth2::PendingLogin login;
	std::chrono::steady_clock::time_point created;
};
std::mutex pending_mutex;
std::unordered_map<string, Pending> pending;

struct LoginBind : public TableFunctionData {
	string secret;
	bool open_browser = true;
	string redirect_url;
	bool has_redirect = false;
};

struct LoginState : public GlobalTableFunctionState {
	bool done = false;
};

unique_ptr<FunctionData> LoginBindFn(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &types,
                                     duckdb_compat::BindNames &names) {
	auto bind = make_uniq<LoginBind>();
	if (input.inputs[0].IsNull()) {
		LoginError("name the secret: servicenow_login('my_secret')");
	}
	bind->secret = input.inputs[0].ToString();
	for (auto &kv : input.named_parameters) {
		auto key = StringUtil::Lower(duckdb_compat::Str(kv.first));
		if (kv.second.IsNull()) {
			continue;
		}
		if (key == "open_browser") {
			bind->open_browser = BooleanValue::Get(kv.second);
		} else if (key == "redirect_url") {
			bind->redirect_url = kv.second.ToString();
			bind->has_redirect = true;
		}
	}
	types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BOOLEAN, LogicalType::VARCHAR,
	         LogicalType::VARCHAR};
	names = {"secret", "instance", "user", "persisted", "stored_in", "url"};
	return std::move(bind);
}

unique_ptr<GlobalTableFunctionState> LoginInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<LoginState>();
}

string RandomHex(size_t bytes) {
	vector<unsigned char> buffer(bytes);
	if (RAND_bytes(buffer.data(), static_cast<int>(bytes)) != 1) {
		throw IOException("servicenow_login: no random bytes");
	}
	static const char digits[] = "0123456789abcdef";
	string out;
	for (auto b : buffer) {
		out += digits[b >> 4];
		out += digits[b & 15];
	}
	return out;
}

//! The instance, or the user on its page, said no.
[[noreturn]] void Refused(const string &secret, const oauth2::LoginError &e) {
	LoginError("the instance refused the login of secret " + SqlText(secret) + " (" +
	           (e.error.Known() ? e.error.Text() : "an OAuth error") + ")");
}

//! Is this parameter in the query of the address?
bool HasParameter(const string &address, const string &name) {
	const auto query = address.substr(MinValue(address.find('?'), address.size()));
	return StringUtil::Contains(query, "?" + name + "=") || StringUtil::Contains(query, "&" + name + "=");
}

int64_t IntSetting(ClientContext &context, const char *name, int64_t fallback) {
	Value v;
	if (duckdb_compat::TryGetContextSetting(context, name, v) && !v.IsNull()) {
		return v.GetValue<int64_t>();
	}
	return fallback;
}

string TextSetting(ClientContext &context, const char *name) {
	Value v;
	if (duckdb_compat::TryGetContextSetting(context, name, v) && !v.IsNull()) {
		return v.ToString();
	}
	return string();
}

//! Opens the URL: the configured program (its only argument, never through a shell), else the default browser.
void OpenBrowser(ClientContext &context, const string &url) {
	auto command = TextSetting(context, "servicenow_login_browser_command");
	if (!command.empty()) {
#ifndef _WIN32
		vector<char *> argv = {const_cast<char *>(command.c_str()), const_cast<char *>(url.c_str()), nullptr};
		// fork and execv, not posix_spawn: macOS's spawn.h does not compile under DuckDB's flags. The child only calls
		// execv and _exit, which is safe in a process with threads.
		pid_t pid = fork();
		if (pid == 0) {
			execv(argv[0], argv.data());
			_exit(127);
		}
		if (pid < 0) {
			LoginError("cannot run servicenow_login_browser_command '" + command + "'");
		}
		std::thread([pid]() {
			int status = 0;
			waitpid(pid, &status, 0);
		}).detach();
		return;
#else
		LoginError("servicenow_login_browser_command is not supported on Windows");
#endif
	}
	if (erpl_web::OAuth2Browser::CanOpenBrowser()) {
		try {
			erpl_web::OAuth2Browser::OpenUrl(url);
		} catch (std::exception &) {
			// the URL is printed anyway
		}
	}
}

//! Listens on the redirect URI, opens the browser, waits for the one redirect of this login. Returns the code.
string WaitForRedirect(ClientContext &context, SnClient &client, const string &secret, const oauth2::PendingLogin &login) {
	unique_ptr<oauth2::LoopbackListener> listener;
	try { // the exact address of the redirect URI, before the URL is shown; never another port
		listener = make_uniq<oauth2::LoopbackListener>(login.redirect_uri);
	} catch (std::runtime_error &) {
		LoginError("cannot listen on " + login.redirect_uri + " (the port is in use); free it, or register another redirect URI with the "
		           "OAuth application and set REDIRECT_URI");
	}

	Printer::Print("servicenow_login: open this address in a browser and sign in, if no browser opens:\n  " + login.url);
	OpenBrowser(context, login.url);

	const auto limit = IntSetting(context, "servicenow_login_timeout", 300);
	http::Canceller canceller;
	canceller.stopped = [&context] { return context.IsInterrupted(); };
	canceller.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(limit);
	try {
		return listener->Wait(login, "the instance", canceller);
	} catch (oauth2::LoginError &e) {
		if (e.problem == oauth2::LoginProblem::CANCELLED) {
			client.CheckInterrupt();
			throw InterruptException();
		}
		if (e.problem == oauth2::LoginProblem::DEADLINE) {
			LoginError("no redirect reached " + login.redirect_uri + " within " + std::to_string(limit) +
			           " seconds; open the address printed above in a browser on this machine, or use "
			           "servicenow_login(..., open_browser := false) and paste the address the browser ends on");
		}
		Refused(secret, e);
	}
}

void LoginScan(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &bind = input.bind_data->Cast<LoginBind>();
	auto &state = input.global_state->Cast<LoginState>();
	if (state.done) {
		duckdb_compat::SetChildCardinality(output, 0);
		return;
	}
	state.done = true;
	Value external;
	if (duckdb_compat::TryGetContextSetting(context, "enable_external_access", external) && !external.IsNull() &&
	    !BooleanValue::Get(external)) {
		LoginError("enable_external_access is off: no browser is started and no listener opened");
	}
	auto creds = ResolveCredentials(context, bind.secret);
	if (creds.kind != AuthKind::OAUTH_AUTHORIZATION_CODE) {
		static const char *names[] = {"basic", "oauth_client_credentials", "oauth_authorization_code", "oauth_jwt_bearer"};
		LoginError("secret " + SqlText(bind.secret) + " uses PROVIDER " + names[static_cast<int>(creds.kind)] +
		           "; only PROVIDER oauth_authorization_code needs a login");
	}
	auto instance = ResolveInstance(context, creds);
	WatchRotations(context);
	SnClient client(context, creds);
	const auto redirect_uri = creds.redirect_uri.empty() ? string("http://localhost:65000/") : creds.redirect_uri;
	try {
		CheckRedirect(redirect_uri);
	} catch (std::invalid_argument &e) {
		LoginError(e.what());
	}

	string code;
	oauth2::PendingLogin login;
	if (bind.has_redirect) { // the second step without a browser
		const auto again = "servicenow_login(" + SqlText(bind.secret) + ", open_browser := false)";
		Pending p;
		{
			std::lock_guard<std::mutex> guard(pending_mutex);
			auto it = pending.find(bind.secret);
			if (it == pending.end() || it->second.instance != instance.base || it->second.client_id != creds.client_id) {
				LoginError("no login of secret " + SqlText(bind.secret) + " is waiting for a redirect; run " + again + " first");
			}
			p = it->second;
			pending.erase(it); // used once, whatever happens
		}
		const auto limit = IntSetting(context, "servicenow_login_timeout", 300);
		if (std::chrono::steady_clock::now() - p.created > std::chrono::seconds(limit)) {
			LoginError("the login of secret " + SqlText(bind.secret) + " waited longer than " + std::to_string(limit) +
			           " seconds for its redirect; start again with " + again);
		}
		login = p.login;
		const auto &address = bind.redirect_url;
		if (!HasParameter(address, "state") || (!HasParameter(address, "code") && !HasParameter(address, "error"))) {
			LoginError("the address has no code and state; paste the whole address the browser ended on (it starts with " +
			           login.redirect_uri + "), or start again with " + again);
		}
		try {
			code = oauth2::CodeFromAddress(login, "the instance", address);
		} catch (oauth2::LoginError &e) {
			Refused(bind.secret, e);
		} catch (std::invalid_argument &) {
			LoginError("the redirect does not belong to the login of secret " + SqlText(bind.secret) +
			           " (its state differs); start again with " + again);
		}
	} else {
		login = oauth2::StartLogin(ProviderOf(instance.base), ClientOf(creds), redirect_uri);
		if (!bind.open_browser) {
			{
				std::lock_guard<std::mutex> guard(pending_mutex);
				pending[bind.secret] = {instance.base, creds.client_id, login, std::chrono::steady_clock::now()};
			}
			vector<Value> row = {Value(bind.secret), Value(instance.base), Value(), Value::BOOLEAN(false), Value(), Value(login.url)};
			for (idx_t i = 0; i < row.size(); i++) {
				output.SetValue(i, 0, row[i]);
			}
			duckdb_compat::SetChildCardinality(output, 1);
			return;
		}
		code = WaitForRedirect(context, client, bind.secret, login);
	}

	auto token = client.ExchangeCode(login, code);
	const auto login_id = RandomHex(16);
	const auto user = client.UserOf(token.access_token); // a mirror belongs to this user
	auto stored_in = PersistLogin(context, bind.secret, token.refresh_token, login_id, false, &user);
	creds.login_id = login_id;
	SeedLogin(creds, token);
	vector<Value> row = {Value(bind.secret), Value(instance.base), user.empty() ? Value() : Value(user), Value::BOOLEAN(true),
	                     Value(stored_in), Value()};
	for (idx_t i = 0; i < row.size(); i++) {
		output.SetValue(i, 0, row[i]);
	}
	duckdb_compat::SetChildCardinality(output, 1);
}

} // namespace

void RegisterLogin(ExtensionLoader &loader) {
	TableFunction login(kLogin, {LogicalType::VARCHAR}, LoginScan, LoginBindFn, LoginInit);
	duckdb_compat::AddNamedParameter(login, "open_browser", LogicalType::BOOLEAN);
	duckdb_compat::AddNamedParameter(login, "redirect_url", LogicalType::VARCHAR);
	CreateTableFunctionInfo info(Named(login, {"secret"}));
	FunctionDescription d;
	d.parameter_names = {"secret"};
	d.description = "servicenow_login(secret, open_browser := true, redirect_url := NULL): signs in for a secret of PROVIDER "
	                "oauth_authorization_code in a browser and stores the refresh token in the secret.";
	d.examples = {"CALL servicenow_login('sn_me')"};
	d.categories = {"servicenow"};
	info.descriptions.push_back(std::move(d));
	loader.RegisterFunction(std::move(info));
}

} // namespace servicenow
} // namespace duckdb
