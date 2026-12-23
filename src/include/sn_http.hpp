#pragma once
#include "duckdb.hpp"
#include "sn_error.hpp"
#include "sn_secret.hpp"
#include "sn_wire.hpp"

#include "datazoo/oauth2/grants.hpp"

#include <atomic>
#include <chrono>
#include <map>
#include <utility>
#include <vector>

namespace duckdb {
namespace servicenow {

using QueryParams = std::vector<std::pair<string, string>>;

struct HttpResponse {
	int status = 0;
	string body;
	std::map<string, string> headers; // lower-cased names
	string Header(const string &lower_name) const {
		auto it = headers.find(lower_name);
		return it == headers.end() ? string() : it->second;
	}
};

//! The governor of one instance, shared by everything in this process that talks to it.
using SharedGovernor = http::SharedGovernor;

//! Another stream of the same scan failed, or the scan is over: not an error of its own.
struct StreamStopped {};

//! The instance did not manage a page of this size: a time-out, or its quota cancelled the request. A smaller one may work.
struct PageTooHeavy {
	string text;
	enum Kind { CANCELLED, TIMEOUT, BYTES } kind; // by the instance; on the way, so the same request may survive; our own limit
};

//! One ServiceNow instance, authenticated. Retries 429/502/503/504 (Retry-After honoured),
//! refreshes an OAuth token once on 401, and throws IOException with the instance's own
//! error text on any other non-2xx answer.
class SnClient {
public:
	SnClient(ClientContext &context, Credentials creds);

	HttpResponse Get(const string &path, const QueryParams &query = {});
	HttpResponse Send(const string &method, const string &path, const QueryParams &query, const string &json_body);

	//! A file's bytes (a GET of `path`), as they came: not redacted, not re-encoded, any content type, at most `max_bytes`
	//! (more is an error before the rest is received). A redirect is an error: credentials go to the instance only.
	//! A non-2xx answer is an error, its text redacted.
	HttpResponse Download(const string &path, size_t max_bytes);

	//! Like Send but returns non-2xx responses instead of throwing (retries still apply).
	HttpResponse SendRaw(const string &method, const string &path, const QueryParams &query,
	                     const string &body, const string &content_type);

	const InstanceUrl &Instance() const {
		return instance;
	}

	//! An authorization-code secret that nobody has logged in with yet: every request would fail.
	bool LoginPending() const;

	//! Another client of the same login and settings, for a request in parallel on its own connection.
	SnClient Sibling() const {
		return SnClient(context, creds);
	}

	static string UserAgent();

	//! For requests that only improve an error text: no retries, and everything this client does ends within `seconds`.
	void BeQuick(int seconds) {
		max_retries = 0;
		deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
	}

	//! A table page that takes too long or is too long throws PageTooHeavy instead of being repeated as it is.
	void ReportHeavy(bool on) {
		report_heavy = on;
	}
	bool ReportsHeavy() const {
		return report_heavy;
	}

	//! This client reads for a scan that announced its streams to the governor. Once `stop` is true, it sends nothing more
	//! and throws StreamStopped.
	void ServeScan(const std::atomic<bool> &stop_p) {
		stop = &stop_p;
	}
	//! Time the last successful request took, without waiting for a permit, pauses and failed attempts.
	double LastMs() const {
		return last_ms;
	}
	//! Waits; ends early like any request when the query is cancelled.
	void Sleep(long ms);
	//! The last answer took much longer than earlier ones of this scan.
	void ReportSlow();
	shared_ptr<SharedGovernor> Governed() const {
		return governor;
	}

	//! Throws when the user cancelled the query.
	void CheckInterrupt();

	//! The text without this client's password, secret or token (a server may echo them).
	string Redact(const string &text) const;

	//! servicenow_login: the authorization code for tokens; once, never resent.
	datazoo::oauth2::TokenAnswer ExchangeCode(const datazoo::oauth2::PendingLogin &login, const string &code);
	//! The user_name a token belongs to (javascript:gs.getUserID(), which the instance evaluates); empty when not readable.
	string UserOf(const string &access_token);

private:
	struct TokenTrace;
	class SecretGrant;
	class SecretLogin;

	//! What to do about a 401 or 403, to append to the instance's own words. `tried`: how often.
	string Advice(int status, int tried) const;
	//! `accept`: the Accept header; `max_bytes`: the most a GET may receive (0: the default limit).
	HttpResponse Exchange(const string &method, const string &target, const string &body, const string &content_type,
	                      http::Authenticator &login, const string &accept = "application/json", size_t max_bytes = 0);
	//! What a request of ours goes through. `method` and `target` are for the error text if TLS cannot be set up.
	http::ExchangeParts Parts(const string &method, const string &target);
	//! Until the query is cancelled, the scan over, or the time of BeQuick up.
	http::Canceller Until() const;
	//! The secret's login, in sn_token.cpp.
	unique_ptr<http::Authenticator> Login();
	datazoo::oauth2::TokenAccess AccessTokens(TokenTrace &trace, const string &identity);

	ClientContext &context;
	Credentials creds;
	InstanceUrl instance;
	http::Origin origin;
	std::shared_ptr<http::Transport> transport; // made by the first request
	int max_retries;
	bool report_heavy = false;
	const std::atomic<bool> *stop = nullptr;
	shared_ptr<SharedGovernor> governor;
	http::Governor::Permit last_permit;
	double last_ms = 0;
	int attempts = 1; // for the last answer
	std::chrono::steady_clock::time_point deadline; // the epoch: none
	string ca_file;
};

//! Makes sure refresh tokens that rotate in this context's queries are written back when each statement ends. Call it
//! before the statements that may refresh (ATTACH, servicenow_login): DuckDB 2.0 runs only the hooks a statement started with.
void WatchRotations(ClientContext &context);

//! The secret as it is now must still be the one ATTACH used (kind, instance, client, client certificate): else its
//! credentials would go to the attached instance. Throws with the advice to ATTACH again.
void CheckSameLogin(const Credentials &attached, const Credentials &now);

//! An answer longer than the request allowed (SnClient::Download's max_bytes); nothing more was received.
class ResponseTooLong : public IOException {
public:
	explicit ResponseTooLong(const string &text) : IOException(text) {
	}
};

//! HTTP 403.
class ForbiddenException : public IOException {
public:
	ForbiddenException(const string &text, string own_words_p) : IOException(text), own_words(std::move(own_words_p)) {
	}
	string own_words; // the instance's, without our advice
};

//! Throws a better text if the instance refused the whole query because of a condition on a field the user may not read.
void ExplainForbiddenField(const ForbiddenException &e, const Credentials &creds, const string &table, const string &query);

class ResultDoc;
//! GET on the Table API: `doc` holds the rows, or an exception says what the instance sent instead.
//! An error inside a 2xx answer is a PageTooHeavy if the client reports these.
HttpResponse GetRows(SnClient &client, const string &path, const QueryParams &query, ResultDoc &doc, bool one_object = false);

//! Plain HTTP call without credentials (used by the loopback-only mock helper).
HttpResponse PlainHttp(ClientContext &context, const InstanceUrl &instance, const string &method, const string &target,
                       const string &body);

} // namespace servicenow
} // namespace duckdb
