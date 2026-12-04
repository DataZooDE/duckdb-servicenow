#pragma once
#include "duckdb.hpp"
#include "sn_error.hpp"
#include "sn_secret.hpp"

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

//! The instance did not manage a page of this size: a time-out, or its quota cancelled the request. A smaller one may work.
struct PageTooHeavy {
	string text;
	bool gateway; // a time-out on the way, which the same request may survive
};

//! One ServiceNow instance, authenticated. Retries 429/502/503/504 (Retry-After honoured),
//! refreshes an OAuth token once on 401, and throws IOException with the instance's own
//! error text on any other non-2xx answer.
class SnClient {
public:
	SnClient(ClientContext &context, Credentials creds);

	HttpResponse Get(const string &path, const QueryParams &query = {});
	HttpResponse Send(const string &method, const string &path, const QueryParams &query, const string &json_body);

	//! Like Send but returns non-2xx responses instead of throwing (retries still apply).
	HttpResponse SendRaw(const string &method, const string &path, const QueryParams &query,
	                     const string &body, const string &content_type);

	const InstanceUrl &Instance() const {
		return instance;
	}

	static string UserAgent();

	//! For requests that only improve an error text: no retries, and everything this client does ends within `seconds`.
	void BeQuick(int seconds) {
		max_retries = 0;
		deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
	}

	//! A read that takes too long throws PageTooHeavy at once instead of being repeated as it is.
	void ReportHeavy(bool on) {
		report_heavy = on;
	}
	bool ReportsHeavy() const {
		return report_heavy;
	}

	//! Throws when the user cancelled the query.
	void CheckInterrupt();

	//! The text without this client's password, secret or token (a server may echo them).
	string Redact(const string &text) const;

private:
	//! What to do about a 401 or 403, to append to the instance's own words.
	string Advice(int status) const;
	void Sleep(long ms);
	string AuthorizationHeader(bool force_refresh);
	HttpResponse Exchange(const string &method, const string &target, const string &body,
	                      const string &content_type, const string &authorization);

	ClientContext &context;
	Credentials creds;
	InstanceUrl instance;
	int max_retries;
	bool report_heavy = false;
	std::chrono::steady_clock::time_point deadline; // the epoch: none
	string ca_file;
	string last_token;
};

class ResultDoc;
//! GET on the Table API: `doc` holds the rows, or an exception says what the instance sent instead.
//! An error inside a 2xx answer is a PageTooHeavy if the client reports these.
HttpResponse GetRows(SnClient &client, const string &path, const QueryParams &query, ResultDoc &doc);

//! Plain HTTP call without credentials (used by the loopback-only mock helper).
HttpResponse PlainHttp(ClientContext &context, const InstanceUrl &instance, const string &method, const string &target,
                       const string &body);

} // namespace servicenow
} // namespace duckdb
