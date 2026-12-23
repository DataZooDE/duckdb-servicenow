#include "sn_http.hpp"

#include "duckdb_compat.hpp"
#include "sn_result.hpp"
#include "sn_token.hpp"
#include "sn_url.hpp"
#include "sn_version.hpp"

#include "yyjson.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <thread>

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace servicenow {

namespace {

//! A read that fails after this long was not just unlucky: the page takes too long.
constexpr std::chrono::seconds kSlowFailure {10};
constexpr size_t kMaxAnswerBytes = size_t(1) << 30;

//! A page beyond this is better read in parts.
size_t MaxPageBytes() {
	static const size_t bytes = [] {
		auto text = std::getenv("SERVICENOW_MAX_PAGE_BYTES"); // for tests
		return text && *text ? static_cast<size_t>(std::atoll(text)) : size_t(64) << 20;
	}();
	return bytes;
}

//! The same page again would take as long, or fail again: a gateway gave up on it at once if it waited for long, otherwise when
//! it does so again.
bool TooSlow(const http::Attempt &a, int attempts) {
	if (a.Answered()) {
		return a.response.status == 504 && (a.took > kSlowFailure || attempts > 1);
	}
	return (a.failure == http::Failure::SEND || a.failure == http::Failure::RECEIVE) && a.took > kSlowFailure;
}

HttpResponse Convert(http::Response &&from) {
	HttpResponse r;
	r.status = from.status;
	r.body = std::move(from.body);
	for (auto &h : from.headers) {
		auto &slot = r.headers[h.first]; // a repeated header (Link) is one comma-separated list
		slot += (slot.empty() ? "" : ",") + h.second;
	}
	return r;
}

int64_t NowMs() {
	return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void RequireExternalAccess(ClientContext &context) {
	Value v;
	if (duckdb_compat::TryGetContextSetting(context, "enable_external_access", v) && !v.IsNull() && !BooleanValue::Get(v)) {
		throw PermissionException("ServiceNow cannot be reached: enable_external_access is false in this session");
	}
}

string PathOnly(const string &target) {
	auto q = target.find('?');
	return q == string::npos ? target : target.substr(0, q);
}

} // namespace

string SnClient::UserAgent() {
	return "duckdb-servicenow/" + ServiceNowVersion();
}

SnClient::SnClient(ClientContext &context_p, Credentials creds_p)
    : context(context_p), creds(std::move(creds_p)), instance(ResolveInstance(context_p, creds)),
      origin(http::ParseUrl(instance.base).origin), max_retries(5) {
	RequireExternalAccess(context);
	governor = Wire::Get().GovernorOf(instance.base);
	Value v;
	if (duckdb_compat::TryGetContextSetting(context, "servicenow_max_retries", v) && !v.IsNull()) {
		max_retries = IntegerValue::Get(v);
	}
	if (duckdb_compat::TryGetContextSetting(context, "servicenow_ca_cert_file", v) && !v.IsNull()) {
		ca_file = v.ToString();
	}
}

void SnClient::CheckInterrupt() {
	if (stop && *stop) {
		throw StreamStopped();
	}
	if (context.IsInterrupted()) {
		throw InterruptException();
	}
}

void SnClient::ReportSlow() {
	std::lock_guard<std::mutex> guard(governor->lock);
	governor->governor.Slow(last_permit, NowMs());
}

void SnClient::Sleep(long ms) {
	auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
	while (std::chrono::steady_clock::now() < until) {
		CheckInterrupt();
		std::this_thread::sleep_for(std::min<std::chrono::steady_clock::duration>(
		    std::chrono::milliseconds(50), until - std::chrono::steady_clock::now()));
	}
}

http::Canceller SnClient::Until() const {
	http::Canceller c;
	c.stopped = [this] { return context.IsInterrupted() || (stop && *stop); };
	if (deadline != std::chrono::steady_clock::time_point()) {
		c.deadline = deadline;
	}
	return c;
}

http::ExchangeParts SnClient::Parts(const string &method, const string &target) {
	if (!transport) {
		try {
			transport = OpenTransport(context, instance, ca_file, creds.client_cert_path, creds.client_key_path);
		} catch (std::invalid_argument &) {
			throw IOException(TrustText(method, target));
		}
	}
	return {*transport, Wire::Get().pool, *governor, http::Clock::System()};
}

HttpResponse SnClient::Exchange(const string &method, const string &target, const string &body, const string &content_type,
                                http::Authenticator &login, const string &accept, size_t max_bytes) {
	const bool read = method == "GET";
	const bool page = report_heavy && read;
	http::Request request;
	request.method = method;
	request.origin = origin;
	request.target = target;
	request.headers = {{"Accept", accept}, {"Accept-Encoding", "identity"}, {"X-UserAgent", UserAgent()}};
	if (!read && method != "DELETE") {
		request.body = body;
		request.content_type = content_type;
	}
	request.repeat = read ? http::Repeat::SAFE : http::Repeat::NOT_PROCESSED_ONLY;
	request.max_body_bytes = max_bytes ? max_bytes : page ? MaxPageBytes() : kMaxAnswerBytes;
	request.brief = stop == nullptr;
	http::Policy policy;
	policy.max_retries = max_retries;
	policy.give_up = [&](const http::Attempt &a, int number) {
		// a write is repeated after a 429 only
		return (!read && !a.Answered()) || (page && TooSlow(a, number)) || RefusedByProxy(a);
	};
	const auto parts = Parts(method, target);
	const auto limit = request.max_body_bytes;
	http::Outcome out;
	try {
		out = http::Exchange(parts, std::move(request), Until(), policy, &login).Run();
	} catch (std::invalid_argument &e) {
		throw InvalidInputException("servicenow: " + string(e.what()));
	}
	auto &a = out.attempt;
	last_permit = out.permit;
	attempts = std::max(out.attempts, 1);
	if (a.failure == http::Failure::CANCELLED || (read && !a.Answered())) {
		CheckInterrupt(); // we may have ended it ourselves
	}
	const auto name = "ServiceNow request " + method + " " + PathOnly(target);
	if (a.failure == http::Failure::TOO_LARGE) {
		const auto text = name + " stopped: the answer is longer than " + std::to_string(limit) + " bytes";
		if (page) {
			throw PageTooHeavy {text, PageTooHeavy::BYTES};
		}
		if (max_bytes) {
			throw ResponseTooLong(text);
		}
		throw IOException(text);
	}
	if (page && TooSlow(a, attempts)) {
		throw PageTooHeavy {a.Answered() ? FormatError(ParseError(a.response.status, Redact(a.response.body)), method, PathOnly(target))
		                                 : name + " failed: " + TransportReason(a),
		                    PageTooHeavy::TIMEOUT};
	}
	if (!a.Answered()) {
		throw IOException(TransportText(method, target, a, attempts, instance.secure));
	}
	last_ms = static_cast<double>(a.took.count());
	return Convert(std::move(a.response));
}

string SnClient::Redact(const string &text) const {
	http::Redactor own;
	own.Add(creds.password);
	own.Add(creds.client_secret);
	own.Add(http::Base64Encode(creds.username + ":" + creds.password)); // the Authorization header; a user name alone may stay
	return LiveSecrets().Redact(own.Redact(text));
}

string SnClient::Advice(int status, int tried_times) const {
	const string tried = tried_times > 1 ? " after " + std::to_string(tried_times) + " attempts" : string();
	switch (status) {
	case 401:
		if (creds.kind != AuthKind::BASIC) {
			return ". " + instance.base + " rejected the login of secret '" + creds.secret_name +
			       "'. Check its CLIENT_ID and CLIENT_SECRET";
		}
		return ". " + instance.base + " rejected the login of secret '" + creds.secret_name +
		       "'. Check its USERNAME and PASSWORD. If they are right, the user may lack the role snc_basic_auth_api_access, "
		       "which recent releases require for password logins: ask the instance's administrator";
	case 403:
		return ". The user of secret '" + creds.secret_name + "' may not read this on " + instance.base +
		       ". Ask the administrator for read access to the table and, on recent releases, for the role "
		       "snc_platform_rest_api_access";
	case 429:
		return ". The instance still limits this user's requests" + tried +
		       ". Run the load later, lower servicenow_max_streams, or ask the administrator about the rate limit";
	case 502:
	case 503:
	case 504:
		return ". The instance or a proxy in front of it was not available" + tried +
		       ". Try again later; servicenow_max_retries sets how often a read is repeated";
	default:
		return "";
	}
}

string SnClient::UserOf(const string &access_token) {
	try {
		FixedLogin login(origin, "Bearer " + access_token);
		auto r = Exchange("GET",
		                  "/api/now/table/sys_user?" + QueryString({{"sysparm_query", "sys_id=javascript:gs.getUserID()"},
		                                                            {"sysparm_fields", "user_name"},
		                                                            {"sysparm_limit", "1"}}),
		                  "", "", login);
		if (r.status < 200 || r.status >= 300) {
			return string();
		}
		auto doc = yyjson_read(r.body.data(), r.body.size(), 0);
		string user;
		if (doc) {
			auto rows = yyjson_obj_get(yyjson_doc_get_root(doc), "result");
			auto first = rows && yyjson_is_arr(rows) ? yyjson_arr_get_first(rows) : nullptr;
			auto name = first ? yyjson_obj_get(first, "user_name") : nullptr;
			if (name && yyjson_is_str(name)) {
				user = yyjson_get_str(name);
			}
			yyjson_doc_free(doc);
		}
		return user;
	} catch (IOException &) {
		return string();
	}
}

bool SnClient::LoginPending() const {
	return creds.kind == AuthKind::OAUTH_AUTHORIZATION_CODE && ResolveCredentials(context, creds.secret_name).login_id.empty();
}

HttpResponse SnClient::SendRaw(const string &method, const string &path, const QueryParams &query, const string &body,
                               const string &content_type) {
	// a refused token is replaced once, for reads
	return Exchange(method, query.empty() ? path : path + "?" + QueryString(query), body, content_type, *Login());
}

HttpResponse SnClient::Send(const string &method, const string &path, const QueryParams &query,
                            const string &json_body) {
	auto r = SendRaw(method, path, query, json_body, "application/json");
	auto err = ParseError(r.status, r.status >= 200 && r.status < 300 ? "" : Redact(r.body));
	if (r.status == 403) {
		auto text = FormatError(err, method, PathOnly(path));
		throw ForbiddenException(text + Advice(r.status, attempts), text);
	}
	if (r.status < 200 || r.status >= 300) {
		throw IOException(FormatError(err, method, PathOnly(path)) + Advice(r.status, attempts));
	}
	// a 200 with an HTML body is a login or hibernation page, not data
	auto first = r.body.find_first_not_of(" \t\r\n");
	if (first != string::npos && r.body[first] == '<') {
		throw IOException(FormatError(ParseError(r.status, Redact(r.body)), method, PathOnly(path)) +
		                  ". Check that INSTANCE is the instance's own address, that the instance is not hibernating, and that no "
		                  "proxy or single sign-on page answers for it");
	}
	return r;
}

HttpResponse SnClient::Download(const string &path, size_t max_bytes) {
	auto r = Exchange("GET", path, "", "", *Login(), "*/*", max_bytes);
	if (r.status >= 300 && r.status < 400) {
		throw IOException("ServiceNow answered GET " + PathOnly(path) + " with " + std::to_string(r.status) +
		                  ", a redirect to another address; it is not followed, so that the login goes to the instance only");
	}
	if (r.status < 200 || r.status >= 300) {
		auto err = ParseError(r.status, Redact(r.body));
		auto text = FormatError(err, "GET", PathOnly(path));
		if (r.status == 403) {
			throw ForbiddenException(text + Advice(r.status, attempts), text);
		}
		throw IOException(text + Advice(r.status, attempts));
	}
	return r; // 2xx: the file's bytes, untouched
}

HttpResponse SnClient::Get(const string &path, const QueryParams &query) {
	return Send("GET", path, query, "");
}

void ExplainForbiddenField(const ForbiddenException &e, const Credentials &creds, const string &table, const string &query) {
	if (!query.empty() && StringUtil::Contains(e.own_words, "present in the query")) {
		throw IOException(e.own_words + ". The user of secret '" + creds.secret_name + "' may not filter " + table + " by one of these fields: " +
		                  query + ". Ask the administrator for read access to the field, or leave the condition out");
	}
}

HttpResponse GetRows(SnClient &client, const string &path, const QueryParams &query_p, ResultDoc &doc, bool one_object) {
	// Paging ends on X-Total-Count or an empty page, never on the Link header. The instance builds that header from the
	// whole URL three times and refuses a long query with 400 "Pagination not supported" (measured: from about 2,350
	// bytes); DuckDB 1.5's HTTP client cannot read a header line over 8 KB either.
	auto query = query_p;
	bool asked = false;
	for (auto &kv : query) {
		asked = asked || kv.first == "sysparm_suppress_pagination_header";
	}
	if (!asked && StringUtil::StartsWith(path, "/api/now/table/")) { // the Table API; the Stats API has no such header
		query.emplace_back("sysparm_suppress_pagination_header", "true");
	}
	auto r = client.Get(path, query);
	string error;
	switch (doc.Parse(r.body, error, one_object)) {
	case ResultKind::OK:
		string().swap(r.body); // parsed: not two copies of a page
		return r;
	case ResultKind::ERROR_BODY: {
		auto text = "ServiceNow answered GET " + path + " with an error after it had started: " + client.Redact(error);
		if (client.ReportsHeavy()) {
			throw PageTooHeavy {text, PageTooHeavy::CANCELLED};
		}
		throw IOException(text);
	}
	default:
		throw IOException("ServiceNow: unexpected response to GET " + path + " (no JSON \"result\" array). Check that INSTANCE points to the "
		                  "instance itself and that no proxy changes the answer");
	}
}

HttpResponse PlainHttp(ClientContext &context, const InstanceUrl &instance, const string &method, const string &target,
                       const string &body) {
	RequireExternalAccess(context);
	http::Request request;
	request.method = method;
	request.origin = http::ParseUrl(instance.base).origin;
	request.target = target;
	request.headers = {{"Accept", "application/json"}, {"Accept-Encoding", "identity"}};
	if (method != "GET" && method != "DELETE") {
		request.body = body;
		request.content_type = "application/json";
	}
	request.max_body_bytes = kMaxAnswerBytes;
	auto a = OpenTransport(context, instance, "")->Open(request.origin)->Send(request, {}, http::Canceller());
	if (!a.Answered()) {
		throw IOException(TransportText(method, target, a, 1, instance.secure));
	}
	return Convert(std::move(a.response));
}

} // namespace servicenow
} // namespace duckdb
