// servicenow_login: PKCE, state and the authorization URL come from datazoo-oauth2; the loopback listener is here, so the wait
// can be interrupted and bounded (docs/design/phase-11-logins.md §1.1).
#include "sn_login.hpp"

#include "sn_functions.hpp"
#include "sn_http.hpp"
#include "sn_oauth.hpp"
#include "sn_secret.hpp"

#include "datazoo/oauth2/oauth2_browser.hpp"
#include "datazoo/oauth2/oauth2_callback_handler.hpp"
#include "datazoo/oauth2/oauth2_types.hpp"
#include "datazoo/oauth2/oauth2_url_pure.hpp"
#include "duckdb/common/printer.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb_compat.hpp"
#define CPPHTTPLIB_OPENSSL_SUPPORT
#include "httplib.hpp"

#include <openssl/rand.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <unordered_map>

#ifndef _WIN32
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;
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
	string instance, client_id, state, verifier, redirect_uri;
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
		pid_t pid;
		vector<char *> argv = {const_cast<char *>(command.c_str()), const_cast<char *>(url.c_str()), nullptr};
		if (posix_spawn(&pid, command.c_str(), nullptr, nullptr, argv.data(), environ) != 0) {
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

struct Finished {
	string code;
	string error; // allowlisted OAuth code and description
};

//! Listens on the redirect URI, opens the browser, waits for one callback with this flow's state.
Finished WaitForRedirect(ClientContext &context, SnClient &client, const Redirect &redirect, const string &redirect_uri,
                         const string &state, const string &url) {
	erpl_web::OAuth2CallbackHandler handler;
	handler.SetExpectedState(state);
	std::mutex lock;
	Finished result;
	std::atomic<bool> done {false};

	auto handle = [&](const duckdb_httplib_openssl::Request &req, duckdb_httplib_openssl::Response &res) {
		const auto got_state = req.get_param_value("state");
		bool matched;
		if (req.has_param("error")) {
			const auto body = "{\"error\":\"" + req.get_param_value("error") + "\",\"error_description\":\"" +
			                  req.get_param_value("error_description") + "\"}";
			matched = handler.HandleError(req.get_param_value("error"), req.get_param_value("error_description"), got_state);
			if (matched) {
				std::lock_guard<std::mutex> guard(lock);
				result.error = DescribeOAuthError(body);
			}
		} else {
			matched = handler.HandleCallback(req.get_param_value("code"), got_state);
			if (matched) {
				std::lock_guard<std::mutex> guard(lock);
				result.code = req.get_param_value("code");
			}
		}
		// a static page that echoes nothing from the request
		res.set_content(matched ? "<html><body><p>The login is done. You can close this window and return to DuckDB.</p></body></html>"
		                        : "<html><body><p>This request does not belong to a login in progress.</p></body></html>",
		                "text/html");
		if (matched) {
			done = true;
		}
	};
	auto busy = [&]() {
		LoginError("cannot listen on " + redirect_uri + " (the port is in use); free it, or register another redirect URI with the "
		           "OAuth application and set REDIRECT_URI");
	};
	// The exact address of the redirect URI, before the URL is shown; never another port. "localhost" may resolve to
	// 127.0.0.1 or ::1 in the browser: both must be ours, or another program on the other one would get the code.
	vector<unique_ptr<duckdb_httplib_openssl::Server>> servers;
	vector<std::thread> listeners;
	struct Stop {
		vector<unique_ptr<duckdb_httplib_openssl::Server>> &servers;
		vector<std::thread> &listeners;
		~Stop() {
			for (auto &s : servers) {
				s->stop();
			}
			for (auto &t : listeners) {
				if (t.joinable()) {
					t.join();
				}
			}
		}
	} stop {servers, listeners};
	auto listen = [&](const char *address) {
		auto server = make_uniq<duckdb_httplib_openssl::Server>();
		server->Get(redirect.path, handle);
		if (!server->bind_to_port(address, redirect.port)) {
			return false;
		}
		auto &ref = *server;
		servers.push_back(std::move(server));
		listeners.emplace_back([&ref]() { ref.listen_after_bind(); });
		return true;
	};
	if (!listen("127.0.0.1")) {
		busy();
	}
	if (redirect.host == "localhost" && !listen("::1")) {
		// no IPv6 here is fine; somebody else on [::1]:port is not
		duckdb_httplib_openssl::Client probe("::1", redirect.port);
		probe.set_connection_timeout(0, 300000);
		if (probe.Get("/")) {
			busy();
		}
	}

	Printer::Print("servicenow_login: open this address in a browser and sign in, if no browser opens:\n  " + url);
	OpenBrowser(context, url);

	const auto limit = IntSetting(context, "servicenow_login_timeout", 300);
	const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(limit);
	while (!done) {
		client.CheckInterrupt();
		if (std::chrono::steady_clock::now() > until) {
			LoginError("no redirect reached " + redirect_uri + " within " + std::to_string(limit) +
			           " seconds; open the address printed above in a browser on this machine, or use "
			           "servicenow_login(..., open_browser := false) and paste the address the browser ends on");
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	std::lock_guard<std::mutex> guard(lock);
	return result;
}

void LoginScan(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &bind = input.bind_data->Cast<LoginBind>();
	auto &state = input.global_state->Cast<LoginState>();
	if (state.done) {
		duckdb_compat::SetChildCardinality(output, 0);
		return;
	}
	state.done = true;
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
	Redirect redirect;
	try {
		redirect = ParseRedirect(redirect_uri);
	} catch (std::invalid_argument &e) {
		LoginError(e.what());
	}

	string code, verifier;
	if (bind.has_redirect) { // the second step without a browser
		Pending p;
		{
			std::lock_guard<std::mutex> guard(pending_mutex);
			auto it = pending.find(bind.secret);
			if (it == pending.end() || it->second.instance != instance.base || it->second.client_id != creds.client_id) {
				LoginError("no login of secret " + SqlText(bind.secret) +
				           " is waiting for a redirect; run servicenow_login(" + SqlText(bind.secret) + ", open_browser := false) first");
			}
			p = it->second;
			pending.erase(it); // used once, whatever happens
		}
		auto params = RedirectParams(bind.redirect_url);
		erpl_web::OAuth2CallbackHandler handler;
		handler.SetExpectedState(p.state);
		if (params.count("error")) {
			if (!handler.HandleError(params["error"], params["error_description"], params["state"])) {
				LoginError("the redirect does not belong to the login of secret " + SqlText(bind.secret) +
				           " (its state differs); start again with servicenow_login(" + SqlText(bind.secret) + ")");
			}
			LoginError("the instance refused the login of secret " + SqlText(bind.secret) + " (" +
			           DescribeOAuthError("{\"error\":\"" + params["error"] + "\",\"error_description\":\"" + params["error_description"] + "\"}") + ")");
		}
		if (!handler.HandleCallback(params["code"], params["state"])) {
			LoginError("the redirect does not belong to the login of secret " + SqlText(bind.secret) +
			           " (its state differs); start again with servicenow_login(" + SqlText(bind.secret) + ")");
		}
		code = params["code"];
		verifier = p.verifier;
	} else {
		verifier = erpl_web::OAuth2Utils::GenerateCodeVerifier();
		const auto flow_state = erpl_web::OAuth2Utils::GenerateState();
		erpl_web::OAuth2Config config;
		config.client_id = creds.client_id;
		config.scope = creds.oauth_scope;
		config.redirect_uri = redirect_uri;
		config.custom_auth_url = instance.base + "/oauth_auth.do";
		config.custom_token_url = instance.base + "/oauth_token.do";
		const auto url =
		    erpl_web::BuildAuthorizationUrlPure(config, erpl_web::OAuth2Utils::GenerateCodeChallengeS256(verifier), flow_state);
		if (!bind.open_browser) {
			{
				std::lock_guard<std::mutex> guard(pending_mutex);
				pending[bind.secret] = {instance.base, creds.client_id, flow_state, verifier, redirect_uri};
			}
			vector<Value> row = {Value(bind.secret), Value(instance.base), Value(), Value::BOOLEAN(false), Value(), Value(url)};
			for (idx_t i = 0; i < row.size(); i++) {
				output.SetValue(i, 0, row[i]);
			}
			duckdb_compat::SetChildCardinality(output, 1);
			return;
		}
		auto finished = WaitForRedirect(context, client, redirect, redirect_uri, flow_state, url);
		if (!finished.error.empty()) {
			LoginError("the instance refused the login of secret " + SqlText(bind.secret) + " (" + finished.error + ")");
		}
		code = finished.code;
	}

	auto token = client.ExchangeCode(code, verifier, redirect_uri);
	const auto login_id = RandomHex(16);
	const auto user = client.UserOf(token.access_token); // a mirror belongs to this user
	auto stored_in = PersistLogin(context, bind.secret, token.refresh_token, login_id, false, &user);
	creds.login_id = login_id;
	SeedLogin(creds, token.access_token, token.refresh_token, token.expires_in);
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
