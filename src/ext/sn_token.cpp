#include "sn_token.hpp"

#include "sn_oauth.hpp"

#include "datazoo/oauth2/token_login.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/printer.hpp"
#include "duckdb/main/client_context_state.hpp"

#include <algorithm>
#include <mutex>

namespace duckdb {
namespace servicenow {

namespace {

constexpr const char *kTokenPath = "/oauth_token.do";

oauth2::TokenStore &Tokens() {
	static auto store = new oauth2::TokenStore(); // never destroyed; a forked child keeps the tokens
	return *store;
}

//! A refresh token that rotated during a query: written into its secret when the statement ends, never from a scan thread.
struct Rotation {
	weak_ptr<DatabaseInstance> db;
	string secret_name, login_id, refresh_token;
};
std::mutex rotation_mutex;
std::vector<Rotation> rotations;

string SqlText(const string &name) {
	string out = "'";
	for (char c : name) {
		out += c == '\'' ? string("''") : string(1, c);
	}
	return out + "'";
}

string LoginAdvice(const string &secret_name) {
	return "CALL servicenow_login(" + SqlText(secret_name) + ")";
}

struct PersistRotations : public ClientContextState {
	void QueryEnd(ClientContext &context) override {
		vector<Rotation> mine;
		{
			std::lock_guard<std::mutex> guard(rotation_mutex);
			for (auto it = rotations.begin(); it != rotations.end();) {
				auto db = it->db.lock();
				if (!db) { // its database is gone
					it = rotations.erase(it);
				} else if (db.get() == context.db.get()) {
					// only the newest rotation of a login counts
					mine.erase(std::remove_if(mine.begin(), mine.end(),
					                          [&](const Rotation &r) {
						                          return r.secret_name == it->secret_name && r.login_id == it->login_id;
					                          }),
					           mine.end());
					mine.push_back(*it);
					it = rotations.erase(it);
				} else {
					++it;
				}
			}
		}
		static std::mutex persisting; // one write-back at a time, in order
		std::lock_guard<std::mutex> one(persisting);
		for (auto &r : mine) {
			try {
				PersistLogin(context, r.secret_name, r.refresh_token, r.login_id, true);
			} catch (std::exception &e) {
				// never fails the query: this process keeps the new token; another process may need a new login
				Printer::Print("servicenow: could not store the new refresh token in secret '" + r.secret_name + "' (" +
				               ErrorData(e).RawMessage() + "); this process keeps using it");
			}
		}
	}
};

//! The login identity a token belongs to (docs/design/logins.md): two users of one OAuth app never share one.
string TokenKey(const Credentials &c) {
	IdentityInput in;
	in.provider = c.kind == AuthKind::OAUTH_JWT_BEARER           ? "jwt_bearer"
	              : c.kind == AuthKind::OAUTH_AUTHORIZATION_CODE ? "authorization_code"
	                                                              : "client_credentials";
	in.instance = c.instance;
	in.client_id = c.client_id;
	in.client_secret = c.client_secret;
	in.scope = c.oauth_scope;
	in.login_id = c.login_id;
	in.jwt_subject = c.jwt_subject;
	in.jwt_key_id = c.jwt_key_id;
	in.private_key_sha256 = c.private_key_sha256;
	in.client_cert_sha256 = c.client_cert_sha256;
	return TokenIdentity(in);
}

bool Success(const http::Attempt &a) {
	return a.Answered() && a.response.status >= 200 && a.response.status < 300;
}

string ErrorText(const oauth2::OAuthError &error) {
	return error.Known() ? error.Text() : "an OAuth error"; // an unknown code may carry anything
}

} // namespace

http::Redactor &LiveSecrets() {
	static auto redactor = new http::Redactor();
	return *redactor;
}

oauth2::Provider ProviderOf(const string &instance_base) {
	oauth2::Provider p;
	p.name = "ServiceNow";
	p.authorization_url = instance_base + "/oauth_auth.do";
	p.token_url = instance_base + kTokenPath;
	// An instance rotates refresh tokens if it is configured to. One that is starting, overloaded or hibernating answers with a
	// 5xx or an HTML page without having looked at the token: that must not cost everybody's login.
	p.refresh_tokens_rotate = true;
	p.errors_keep_refresh_token = true;
	return p;
}

oauth2::Client ClientOf(const Credentials &creds) {
	oauth2::Client c;
	c.id = creds.client_id;
	c.secret = creds.client_secret;
	c.scope = creds.oauth_scope;
	return c;
}

std::string FixedLogin::Identity() const {
	oauth2::LoginParts parts;
	parts.provider = "fixed";
	parts.login = value;
	return oauth2::LoginIdentity(parts);
}

//! What the token endpoint answered last, for our error texts.
struct SnClient::TokenTrace {
	http::Attempt last;
	int attempts = 1;
	int before = 0; // attempts that were repeated
};

oauth2::TokenAccess SnClient::AccessTokens(TokenTrace &trace, const string &identity) {
	oauth2::TokenAccess access {Parts("POST", kTokenPath)};
	access.redactor = &LiveSecrets();
	access.timeout = std::chrono::seconds(300);
	access.policy.max_retries = max_retries;
	access.policy.give_up = [&trace](const http::Attempt &a, int number) {
		trace.before = number;
		return RefusedByProxy(a);
	};
	access.policy.observe = [&trace](const http::Request &, const http::Attempt &a) {
		trace.last = a;
		trace.attempts = trace.before + 1;
	};
	access.identity = identity;
	return access;
}

//! Gets the tokens of one secret, and says what went wrong in terms of that secret. A failure is a LoginError whose text is
//! ready for the user: every stream that waited for the token shows it.
class SnClient::SecretGrant : public oauth2::Grant {
public:
	SecretGrant(SnClient &client_p, const Credentials &live_p, const string &identity_p)
	    : client(client_p), live(live_p), identity(identity_p), name(SqlText(live_p.secret_name)) {
	}

	Result Fetch(const std::string &refresh_token, const http::Canceller &canceller) override {
		TokenTrace trace;
		try {
			switch (live.kind) {
			case AuthKind::OAUTH_AUTHORIZATION_CODE: {
				auto stored = [this] { // the token in the secret, if it belongs to this login
					auto again = ResolveCredentials(client.context, live.secret_name);
					return again.login_id == live.login_id ? again.refresh_token : string();
				};
				return oauth2::RefreshGrant(client.AccessTokens(trace, identity), ProviderOf(client.instance.base), ClientOf(live), Tokens(),
				                            identity, stored, nullptr)
				    .Fetch(refresh_token, canceller);
			}
			case AuthKind::OAUTH_JWT_BEARER:
				return SendAssertion(trace, canceller);
			default:
				return oauth2::ClientCredentialsGrant(client.AccessTokens(trace, identity), ProviderOf(client.instance.base), ClientOf(live))
				    .Fetch(refresh_token, canceller);
			}
		} catch (oauth2::LoginError &e) {
			if (e.problem == oauth2::LoginProblem::CANCELLED || e.problem == oauth2::LoginProblem::DEADLINE) {
				throw;
			}
			throw oauth2::LoginError(e.problem, Explain(e, trace), e.error);
		}
	}

	void Rotated(const std::string &refresh_token) override {
		try {
			{
				std::lock_guard<std::mutex> guard(rotation_mutex);
				rotations.push_back({weak_ptr<DatabaseInstance>(client.context.db), live.secret_name, live.login_id, refresh_token});
			}
			WatchRotations(client.context); // in time for the next statement if not already watched
		} catch (std::exception &) {
			// this process keeps the new token
		}
	}

private:
	//! The JWT bearer grant (RFC 7523 §2.1). A JWT id works once: a busy instance gets a new assertion, a lost answer is an error.
	Result SendAssertion(TokenTrace &trace, const http::Canceller &canceller) {
		const auto pem = ReadCredentialFile(client.context, "PRIVATE_KEY_PATH", live.private_key_path);
		for (int attempt = 0;; attempt++) {
			JwtRequest jwt;
			jwt.client_id = live.client_id;
			jwt.subject = live.jwt_subject;
			jwt.key_id = live.jwt_key_id;
			string assertion;
			try {
				assertion = MakeAssertion(jwt, pem);
			} catch (std::exception &e) {
				throw InvalidInputException("servicenow: PRIVATE_KEY_PATH '" + live.private_key_path + "': " + e.what());
			}
			auto request = oauth2::MakeTokenRequest(ProviderOf(client.instance.base), ClientOf(live),
			                                        {{"grant_type", "urn:ietf:params:oauth:grant-type:jwt-bearer"}, {"assertion", assertion}});
			for (auto &secret : request.secrets) {
				LiveSecrets().Add(secret);
			}
			auto access = client.AccessTokens(trace, identity);
			const auto a = http::Exchange(access.parts, std::move(request.request), canceller, access.policy).Run().attempt;
			if (a.failure == http::Failure::CANCELLED || a.failure == http::Failure::DEADLINE) {
				throw oauth2::LoginError(a.failure == http::Failure::CANCELLED ? oauth2::LoginProblem::CANCELLED : oauth2::LoginProblem::DEADLINE,
				                         a.error);
			}
			const int status = a.response.status;
			if ((status == 429 || status == 502 || status == 503 || status == 504) && attempt < client.max_retries) {
				client.Sleep(500L << std::min(attempt, 5));
				continue;
			}
			Result out;
			string why;
			if (!Success(a) || !oauth2::ParseTokenAnswer(a.response.body, out.tokens, why)) {
				throw oauth2::LoginError(oauth2::LoginProblem::REFUSED, why, oauth2::ParseErrorAnswer(a.response.body, request.secrets));
			}
			out.tokens.refresh_token.clear(); // the key is the login
			if (out.tokens.expires_in <= 0) {
				out.tokens.expires_in = 1800;
			}
			LiveSecrets().Add(out.tokens.access_token);
			return out;
		}
	}

	string Explain(const oauth2::LoginError &e, const TokenTrace &trace) const {
		using Problem = oauth2::LoginProblem;
		const auto &a = trace.last;
		const auto login = LoginAdvice(live.secret_name);
		if (live.kind == AuthKind::OAUTH_AUTHORIZATION_CODE) {
			if (e.problem == Problem::NEEDS_LOGIN && !e.error.Known()) { // nothing was sent
				return "servicenow: secret " + name + " needs a new login: its last refresh token may be used up: " + login;
			}
			if (e.problem == Problem::LOST) {
				return "servicenow: the answer to the refresh of secret " + name + " was lost, so its refresh token may be used up: " + login;
			}
			if (e.problem != Problem::UNAVAILABLE && e.error.Known()) {
				return "servicenow: the login of secret " + name + " expired or was revoked (" + ErrorText(e.error) + "): " + login;
			}
		}
		if (!a.Answered()) {
			return TransportText("POST", kTokenPath, a, trace.attempts, client.instance.secure);
		}
		const auto status = a.response.status;
		if (live.kind == AuthKind::OAUTH_AUTHORIZATION_CODE) {
			return Success(a) ? "ServiceNow's answer to the refresh of secret " + name + " has no access_token"
			                  : "servicenow: ServiceNow answered " + std::to_string(status) + " to the refresh of secret " + name +
			                        "; try again later" + (status == 429 ? " (the instance still limits requests)" : "");
		}
		if (live.kind == AuthKind::OAUTH_JWT_BEARER) {
			return Success(a) ? "ServiceNow's answer to the JWT of secret '" + live.secret_name + "' has no access_token"
			                  : "ServiceNow refused the JWT of secret '" + live.secret_name + "' (" + ErrorText(e.error) +
			                        "). Check that JWT_KEY_ID names the certificate of PRIVATE_KEY_PATH in the instance's JWT "
			                        "verifier map, and that JWT_SUBJECT is a user's user_name";
		}
		if (Success(a)) {
			return "ServiceNow token response from " + client.instance.base + kTokenPath + " has no access_token. Check that "
			       "CLIENT_ID belongs to an OAuth client on this instance that allows the client credentials grant";
		}
		return FormatError(ParseError(status, client.Redact(a.response.body)), "POST", kTokenPath) + client.Advice(status, trace.attempts);
	}

	SnClient &client;
	const Credentials &live;
	const string &identity;
	const string name;
};

//! The login of a secret with tokens.
class SnClient::SecretLogin : public http::Authenticator {
public:
	explicit SecretLogin(SnClient &client_p) : client(client_p) {
	}
	const http::Origin &For() const override {
		return client.origin;
	}
	std::string Identity() const override {
		return identity;
	}
	std::string Authorization(const std::string &rejected, const http::Canceller &canceller) override {
		// the secret as it is now: a login may have happened after ATTACH copied the credentials
		const Credentials live =
		    client.creds.kind == AuthKind::OAUTH_AUTHORIZATION_CODE ? ResolveCredentials(client.context, client.creds.secret_name) : client.creds;
		CheckSameLogin(client.creds, live);
		if (live.kind == AuthKind::OAUTH_AUTHORIZATION_CODE && live.login_id.empty()) {
			throw InvalidInputException("servicenow: secret " + SqlText(live.secret_name) + " has no login yet: " + LoginAdvice(live.secret_name));
		}
		identity = TokenKey(live);
		SecretGrant grant(client, live, identity);
		try {
			return oauth2::TokenLogin(client.origin, identity, Tokens(), grant).Authorization(rejected, canceller);
		} catch (oauth2::LoginError &e) {
			if (e.problem == oauth2::LoginProblem::CANCELLED) {
				client.CheckInterrupt();
				throw InterruptException();
			}
			if (e.problem == oauth2::LoginProblem::DEADLINE) {
				http::Attempt late;
				late.failure = http::Failure::DEADLINE;
				throw IOException(TransportText("POST", kTokenPath, late, 1, client.instance.secure));
			}
			throw IOException(string(e.what()));
		}
	}

private:
	SnClient &client;
	string identity;
};

unique_ptr<http::Authenticator> SnClient::Login() {
	if (creds.kind == AuthKind::BASIC) {
		return make_uniq<FixedLogin>(origin, "Basic " + http::Base64Encode(creds.username + ":" + creds.password));
	}
	return make_uniq<SecretLogin>(*this);
}

oauth2::TokenAnswer SnClient::ExchangeCode(const oauth2::PendingLogin &login, const string &code) {
	TokenTrace trace;
	auto access = AccessTokens(trace, string());
	access.policy.max_retries = 0; // a code works once: it goes out once, whatever happens
	oauth2::TokenAnswer tokens;
	try {
		tokens = oauth2::ExchangeCode(access, ProviderOf(instance.base), ClientOf(creds), login, code, Until());
	} catch (oauth2::LoginError &e) {
		if (e.problem == oauth2::LoginProblem::CANCELLED) {
			CheckInterrupt();
			throw InterruptException();
		}
		if (!trace.last.Answered()) {
			throw IOException(TransportText("POST", kTokenPath, trace.last, 1, instance.secure));
		}
		if (!Success(trace.last)) {
			throw IOException("servicenow_login: the instance refused the login of secret " + SqlText(creds.secret_name) + " (" +
			                  ErrorText(e.error) + ")");
		}
	}
	if (tokens.access_token.empty() || tokens.refresh_token.empty()) {
		throw IOException("servicenow_login: the instance's answer for secret " + SqlText(creds.secret_name) + " has no " +
		                  (tokens.access_token.empty() ? "access_token" : "refresh_token") +
		                  "; check that the OAuth application issues refresh tokens");
	}
	return tokens;
}

void CheckSameLogin(const Credentials &attached, const Credentials &now) {
	if (now.kind != attached.kind || now.instance != attached.instance || now.client_id != attached.client_id ||
	    now.client_cert_sha256 != attached.client_cert_sha256) {
		throw InvalidInputException("servicenow: secret " + SqlText(attached.secret_name) +
		                            " changed since ATTACH (another instance, client, provider or client certificate); DETACH " +
		                            "and ATTACH it again");
	}
}

void WatchRotations(ClientContext &context) {
	context.registered_state->GetOrCreate<PersistRotations>("servicenow_persist_rotations");
}

void SeedLogin(const Credentials &creds, const oauth2::TokenAnswer &tokens) {
	Tokens().Seed(TokenKey(creds), tokens); // the same identity a lookup computes, mTLS included
}

} // namespace servicenow
} // namespace duckdb
