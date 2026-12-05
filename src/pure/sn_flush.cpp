#include "sn_flush.hpp"

#include "sn_error.hpp"
#include "sn_url.hpp"
#include "yyjson.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <map>

using namespace duckdb_yyjson;

namespace duckdb {
namespace servicenow {

const char *OpName(ChangeOp op) {
	return op == ChangeOp::INSERT ? "insert" : op == ChangeOp::UPDATE ? "update" : "delete";
}

const char *OutcomeName(Outcome o) {
	switch (o) {
	case Outcome::APPLIED:
		return "applied";
	case Outcome::REJECTED:
		return "rejected";
	case Outcome::UNKNOWN:
		return "unknown";
	case Outcome::SKIPPED:
		return "skipped";
	default:
		return "";
	}
}

const char *VerificationName(Verification v) {
	switch (v) {
	case Verification::MATCHED:
		return "matched";
	case Verification::DIFFERENT:
		return "different";
	case Verification::UNVERIFIABLE:
		return "unverifiable";
	default:
		return "";
	}
}

namespace {

//! What a batch request holds besides its sub-requests: {"batch_request_id":"<n>","rest_requests":[...]}
constexpr size_t kEnvelope = 64;

const char kBase64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string Str(yyjson_val *v) {
	if (yyjson_is_str(v)) {
		return yyjson_get_str(v);
	}
	if (yyjson_is_int(v)) {
		return std::to_string(yyjson_get_sint(v));
	}
	return std::string();
}

//! The path of a sub-request: the table, the record, the fields to echo.
std::string Url(const Change &c) {
	if (c.route == Route::IMPORT_SET) {
		return "/api/now/import/" + c.table;
	}
	if (c.route == Route::IRE) {
		return "/api/now/identifyreconcile?sysparm_data_source=" + UrlEncode(c.data_source);
	}
	std::string url = "/api/now/table/" + c.table;
	if (c.op != ChangeOp::INSERT) {
		url += "/" + c.sys_id;
	}
	if (c.op == ChangeOp::DELETE) {
		return url;
	}
	url += "?sysparm_fields=sys_id";
	for (auto &f : c.fields) {
		url += "," + f.name;
	}
	return url + "&sysparm_input_display_value=false&sysparm_exclude_reference_link=true";
}

std::string Body(const Change &c) {
	if (c.op == ChangeOp::DELETE) {
		return std::string();
	}
	std::string values = "{";
	if ((c.op == ChangeOp::INSERT && c.route == Route::TABLE) || (c.route == Route::IRE && c.op == ChangeOp::UPDATE)) {
		values += "\"sys_id\":\"" + JsonEscaped(c.sys_id) + "\"";
	}
	for (auto &f : c.fields) {
		values += (values.size() > 1 ? "," : "") + std::string("\"") + JsonEscaped(f.name) + "\":\"" + JsonEscaped(f.value) + "\"";
	}
	values += "}";
	if (c.route == Route::IRE) {
		return "{\"items\":[{\"className\":\"" + JsonEscaped(c.table) + "\",\"values\":" + values + "}]}";
	}
	return values;
}

std::string SubRequest(const Change &c, const std::string &id) {
	auto body = Body(c);
	return "{\"id\":\"" + id + "\",\"method\":\"" +
	       (c.op == ChangeOp::INSERT || c.route != Route::TABLE ? "POST" : c.op == ChangeOp::UPDATE ? "PATCH" : "DELETE") +
	       "\",\"url\":\"" + JsonEscaped(Url(c)) +
	       "\",\"headers\":[{\"name\":\"Content-Type\",\"value\":\"application/json\"},{\"name\":\"Accept\",\"value\":"
	       "\"application/json\"}],\"body\":\"" +
	       Base64Encode(body) + "\"}";
}

//! An integer as digits without sign noise and leading zeros; "" if it is not one.
std::string IntegerText(const std::string &s) {
	size_t i = 0;
	bool negative = false;
	if (i < s.size() && (s[i] == '+' || s[i] == '-')) {
		negative = s[i] == '-';
		i++;
	}
	while (i + 1 < s.size() && s[i] == '0') {
		i++;
	}
	if (i >= s.size() || s.find_first_not_of("0123456789", i) != std::string::npos) {
		return std::string();
	}
	auto digits = s.substr(i);
	return negative && digits != "0" ? "-" + digits : digits;
}

bool SameInteger(const std::string &a, const std::string &b) {
	auto x = IntegerText(a), y = IntegerText(b);
	return x.empty() || y.empty() ? a == b : x == y;
}

std::string WithThousands(size_t n) {
	auto s = std::to_string(n);
	for (int i = static_cast<int>(s.size()) - 3; i > 0; i -= 3) {
		s.insert(static_cast<size_t>(i), ",");
	}
	return s;
}

bool SameNumber(const std::string &a, const std::string &b) {
	char *end_a = nullptr, *end_b = nullptr;
	const double x = std::strtod(a.c_str(), &end_a), y = std::strtod(b.c_str(), &end_b);
	if (a.empty() || b.empty() || *end_a || *end_b) {
		return a == b;
	}
	return x == y;
}

std::string Was(size_t n) {
	return std::to_string(n) + (n == 1 ? " was" : " were");
}

std::string Counted(size_t n) {
	return std::to_string(n) + (n == 1 ? " change" : " changes");
}

std::string Applied(size_t n) {
	return Was(n) + (n == 1 ? " applied and stays applied" : " applied and stay applied");
}

std::string Name(const Change &c) {
	return std::string(c.op == ChangeOp::INSERT ? "insert into " : c.op == ChangeOp::UPDATE ? "update of " : "delete of ") + c.table +
	       (c.sys_id.empty() ? std::string() : " " + c.sys_id);
}

//! "a, b and c" of the counts that are not zero.
std::string Listed(const std::vector<std::string> &parts) {
	std::string out;
	for (size_t i = 0; i < parts.size(); i++) {
		out += (i == 0 ? "" : i + 1 == parts.size() ? " and " : ", ") + parts[i];
	}
	return out;
}

} // namespace

std::string Base64Encode(const std::string &in) {
	std::string out;
	out.reserve((in.size() + 2) / 3 * 4);
	size_t i = 0;
	for (; i + 2 < in.size(); i += 3) {
		const uint32_t n = (uint8_t(in[i]) << 16) | (uint8_t(in[i + 1]) << 8) | uint8_t(in[i + 2]);
		out += kBase64[n >> 18];
		out += kBase64[(n >> 12) & 63];
		out += kBase64[(n >> 6) & 63];
		out += kBase64[n & 63];
	}
	if (i + 1 == in.size()) {
		const uint32_t n = uint8_t(in[i]) << 16;
		out += kBase64[n >> 18];
		out += kBase64[(n >> 12) & 63];
		out += "==";
	} else if (i + 2 == in.size()) {
		const uint32_t n = (uint8_t(in[i]) << 16) | (uint8_t(in[i + 1]) << 8);
		out += kBase64[n >> 18];
		out += kBase64[(n >> 12) & 63];
		out += kBase64[(n >> 6) & 63];
		out += '=';
	}
	return out;
}

bool Base64Decode(const std::string &in, std::string &out) {
	out.clear();
	if (in.size() % 4 != 0) {
		return false;
	}
	uint32_t n = 0;
	int bits = 0;
	size_t pad = 0;
	for (size_t i = 0; i < in.size(); i++) {
		const char ch = in[i];
		if (ch == '=') {
			if (i + 2 < in.size() || ++pad > 2) {
				return false;
			}
			continue;
		}
		if (pad) {
			return false;
		}
		auto at = std::strchr(kBase64, ch);
		if (!at || !ch) {
			return false;
		}
		n = (n << 6) | uint32_t(at - kBase64);
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			out += char((n >> bits) & 0xff);
		}
	}
	return true;
}

Flush::Flush(std::vector<Change> changes_p, FlushLimits limits_p, std::function<std::string(const std::string &)> redact_p)
    : changes(std::move(changes_p)), limits(limits_p), redact(std::move(redact_p)), resends(changes.size(), 0) {
	for (size_t i = 0; i < changes.size(); i++) {
		queue.push_back(i);
		if (changes[i].op == ChangeOp::INSERT) {
			inserted.insert(changes[i].sys_id);
		}
	}
	limits.batch_size = std::max<size_t>(1, limits.batch_size);
}

std::string Flush::Redacted(const std::string &text) const {
	return redact ? redact(text) : text;
}

void Flush::Settle(size_t i, Outcome status, int http_status, std::string message, std::string detail) {
	auto &c = changes[i];
	c.status = status;
	if (http_status) {
		c.http_status = http_status;
	}
	c.error_message = Redacted(message);
	c.error_detail = Redacted(detail);
	if (status != Outcome::APPLIED && !c.sys_id.empty()) {
		broken.insert(c.sys_id);
	}
}

void Flush::Stop(const std::string &why) {
	stopped = true;
	while (!queue.empty()) {
		Settle(queue.front(), Outcome::SKIPPED, 0, "not sent: " + why);
		queue.pop_front();
	}
}

bool Flush::Next(std::vector<size_t> &batch, std::string &request_json) {
	batch.clear();
	std::set<std::string> in_batch, created_here;
	std::string subs;
	size_t bytes = kEnvelope;
	while (!queue.empty() && !stopped) {
		const auto i = queue.front();
		auto &c = changes[i];
		if (broken.count(c.sys_id)) {
			queue.pop_front();
			Settle(i, Outcome::SKIPPED, 0, "not sent: an earlier change of this record was not applied");
			continue;
		}
		std::string missing;
		for (auto &to : c.points_to) {
			if (inserted.count(to) && broken.count(to)) {
				missing = to;
				break;
			}
		}
		if (!missing.empty()) {
			queue.pop_front();
			Settle(i, Outcome::SKIPPED, 0, "not sent: it points to " + c.table + " " + missing + ", whose INSERT was not applied");
			continue;
		}
		bool child = false;
		for (auto &to : c.points_to) {
			child = child || created_here.count(to);
		}
		// a transform map's coalesce and IRE's identification are unknown here: such a change goes alone
		if (c.route != Route::TABLE && !batch.empty()) {
			break;
		}
		auto sub = SubRequest(c, std::to_string(i + 1));
		if (kEnvelope + sub.size() > limits.max_bytes) {
			queue.pop_front();
			Settle(i, Outcome::SKIPPED, 0,
			       "not sent: one request cannot carry this change (more than " + WithThousands(limits.max_bytes) + " bytes)");
			continue;
		}
		if (batch.size() >= limits.batch_size || bytes + 1 + sub.size() > limits.max_bytes || in_batch.count(c.sys_id) || child) {
			break;
		}
		queue.pop_front();
		batch.push_back(i);
		if (!c.sys_id.empty()) {
			in_batch.insert(c.sys_id);
		}
		if (c.op == ChangeOp::INSERT && !c.sys_id.empty()) {
			created_here.insert(c.sys_id);
		}
		bytes += (subs.empty() ? 0 : 1) + sub.size();
		subs += (subs.empty() ? "" : ",") + sub;
		if (c.route != Route::TABLE) {
			break;
		}
	}
	if (batch.empty()) {
		return false;
	}
	batches++;
	request_json = "{\"batch_request_id\":\"" + std::to_string(batches) + "\",\"rest_requests\":[" + subs + "]}";
	return true;
}

void Flush::Requeue(std::vector<size_t> again) {
	std::vector<size_t> back;
	for (auto i : again) {
		if (++resends[i] > limits.max_resends) {
			Settle(i, Outcome::SKIPPED, 0,
			       "not sent: ServiceNow did not run it in " + std::to_string(resends[i]) +
			           (resends[i] == 1 ? " attempt" : " attempts") + " (rate limit or the batch's time limit)");
		} else {
			back.push_back(i);
		}
	}
	for (auto it = back.rbegin(); it != back.rend(); ++it) {
		queue.push_front(*it);
	}
	if (!again.empty()) {
		limits.batch_size = std::max<size_t>(1, limits.batch_size / 2);
	}
}

void Flush::Verify(Change &c, const void *result_p) {
	auto result = static_cast<yyjson_val *>(const_cast<void *>(result_p));
	bool different = false, unverifiable = false;
	std::string names, detail;
	for (auto &f : c.fields) {
		auto cell = yyjson_obj_get(result, f.name.c_str());
		if (f.check == Check::NONE || !cell || !(yyjson_is_str(cell) || yyjson_is_num(cell) || yyjson_is_bool(cell))) {
			unverifiable = true;
			continue;
		}
		auto stored = yyjson_is_bool(cell) ? std::string(yyjson_get_bool(cell) ? "true" : "false")
		              : yyjson_is_str(cell) ? std::string(yyjson_get_str(cell))
		              : yyjson_is_real(cell) ? std::to_string(yyjson_get_real(cell))
		                                     : std::to_string(yyjson_get_sint(cell));
		const bool same = f.check == Check::NUMBER    ? SameNumber(f.value, stored)
		                  : f.check == Check::INTEGER ? SameInteger(f.value, stored)
		                                              : f.value == stored;
		if (!same) {
			different = true;
			names += (names.empty() ? "" : ", ") + f.name;
			auto entry = std::string("{\"field\":\"") + JsonEscaped(f.name) + "\",\"sent\":\"" + JsonEscaped(Redacted(f.value)) +
			             "\",\"stored\":\"" + JsonEscaped(Redacted(stored)) + "\"}";
			if (detail.size() + entry.size() < 4000) {
				detail += (detail.empty() ? "" : ",") + entry;
			}
		}
	}
	if (different) {
		c.verification = Verification::DIFFERENT;
		c.error_message = "ServiceNow stored a different value for " + names +
		                  ": a business rule, a calculated field or a field ACL decided";
		c.error_detail = "[" + detail + "]";
	} else {
		c.verification = unverifiable ? Verification::UNVERIFIABLE : Verification::MATCHED;
	}
}

void Flush::Answered(const std::vector<size_t> &batch, const std::string &response_json) {
	auto doc = yyjson_read(response_json.data(), response_json.size(), 0);
	auto root = doc ? yyjson_doc_get_root(doc) : nullptr;
	auto served = yyjson_obj_get(root, "serviced_requests");
	auto unserved = yyjson_obj_get(root, "unserviced_requests");
	if (!yyjson_is_obj(root) || !yyjson_is_arr(served)) {
		yyjson_doc_free(doc);
		Lost(batch, "the answer to the batch request was not JSON");
		return;
	}
	std::map<std::string, std::vector<yyjson_val *>> answers;
	size_t idx, max;
	yyjson_val *entry;
	yyjson_arr_foreach(served, idx, max, entry) {
		answers[Str(yyjson_obj_get(entry, "id"))].push_back(entry);
	}
	std::map<std::string, int> not_run;
	if (yyjson_is_arr(unserved)) {
		yyjson_arr_foreach(unserved, idx, max, entry) {
			not_run[yyjson_is_obj(entry) ? Str(yyjson_obj_get(entry, "id")) : Str(entry)]++;
		}
	}
	std::vector<size_t> again;
	for (auto i : batch) {
		auto &c = changes[i];
		const auto id = std::to_string(i + 1);
		auto found = answers.find(id);
		const size_t times = (found == answers.end() ? 0 : found->second.size()) + (not_run.count(id) ? not_run[id] : 0);
		if (times != 1) {
			Settle(i, Outcome::UNKNOWN, 0, "the answer did not account for it");
			continue;
		}
		if (found == answers.end()) {
			again.push_back(i);
			continue;
		}
		const int status = static_cast<int>(yyjson_get_sint(yyjson_obj_get(found->second[0], "status_code")));
		std::string body;
		auto encoded = yyjson_obj_get(found->second[0], "body");
		if (encoded && !yyjson_is_null(encoded) && !Base64Decode(Str(encoded), body)) {
			Settle(i, Outcome::UNKNOWN, status, "the answer did not account for it");
			continue;
		}
		if (status == 429) {
			again.push_back(i);
			continue;
		}
		if (status >= 400 && status < 500) {
			auto e = ParseError(status, body);
			Settle(i, Outcome::REJECTED, status, e.message, e.detail);
			continue;
		}
		if (status < 200 || status >= 300) {
			auto e = ParseError(status, body);
			Settle(i, Outcome::UNKNOWN, status, "ServiceNow answered " + std::to_string(status) + (e.message.empty() ? "" : ": " + e.message),
			       e.detail);
			continue;
		}
		if (c.route == Route::IMPORT_SET) {
			DecodeImport(i, status, body);
			continue;
		}
		if (c.route == Route::IRE) {
			DecodeIre(i, status, body);
			continue;
		}
		if (c.op == ChangeOp::DELETE) {
			Settle(i, Outcome::APPLIED, status, "");
			continue;
		}
		auto sub = yyjson_read(body.data(), body.size(), 0);
		auto result = sub ? yyjson_obj_get(yyjson_doc_get_root(sub), "result") : nullptr;
		if (!yyjson_is_obj(result) || Str(yyjson_obj_get(result, "sys_id")) != c.sys_id) {
			Settle(i, Outcome::UNKNOWN, status, "the answer did not show the record");
		} else {
			Settle(i, Outcome::APPLIED, status, "");
			Verify(c, result);
		}
		yyjson_doc_free(sub);
	}
	yyjson_doc_free(doc);
	Requeue(std::move(again));
	for (auto i : batch) { // what a transform map or IRE did is not known: nothing more is sent after it
		if (changes[i].route != Route::TABLE && changes[i].status == Outcome::UNKNOWN) {
			Stop("the flush stopped");
			break;
		}
	}
}

void Flush::DecodeImport(size_t i, int status, const std::string &body) {
	auto &c = changes[i];
	const std::string advice = "; check by the coalesce field before running it again";
	auto doc = yyjson_read(body.data(), body.size(), 0);
	auto results = doc ? yyjson_obj_get(yyjson_doc_get_root(doc), "result") : nullptr;
	std::string statuses, errors, target_table, target_sys_id;
	bool readable = yyjson_is_arr(results) && yyjson_arr_size(results) > 0, written = false, failed = false, all_ignored = true;
	size_t idx, max;
	yyjson_val *r;
	if (readable) {
		yyjson_arr_foreach(results, idx, max, r) {
			const auto st = yyjson_is_obj(r) ? Str(yyjson_obj_get(r, "status")) : std::string();
			if (st != "inserted" && st != "updated" && st != "ignored" && st != "skipped" && st != "error") {
				readable = false; // an answer we do not understand is never taken for success
				break;
			}
			statuses += (statuses.empty() ? "" : ",") + st;
			if (st == "error") {
				failed = true;
				auto msg = Str(yyjson_obj_get(r, "error_message"));
				if (msg.empty()) {
					msg = Str(yyjson_obj_get(r, "status_message"));
				}
				errors += (errors.empty() ? "" : "; ") + std::string("the transform map ") + Str(yyjson_obj_get(r, "transform_map")) + ": " + msg;
			} else if (st == "inserted" || st == "updated") {
				written = true;
				if (target_sys_id.empty()) {
					target_table = Str(yyjson_obj_get(r, "table"));
					target_sys_id = Str(yyjson_obj_get(r, "sys_id"));
				}
			}
			all_ignored = all_ignored && (st == "ignored" || st == "skipped");
		}
	}
	yyjson_doc_free(doc);
	c.transform_status = statuses;
	c.target_table = target_table;
	c.target_sys_id = target_sys_id;
	if (!readable) {
		Settle(i, Outcome::UNKNOWN, status, "the answer did not show what the transform map did" + advice);
	} else if (failed && written) {
		Settle(i, Outcome::UNKNOWN, status, "the transform maps applied it in part (" + errors + ")" + advice);
	} else if (failed) {
		Settle(i, Outcome::REJECTED, status, errors);
	} else {
		Settle(i, Outcome::APPLIED, status, all_ignored ? "the transform map wrote nothing for this row" : "");
		c.verification = Verification::UNVERIFIABLE;
	}
}

void Flush::DecodeIre(size_t i, int status, const std::string &body) {
	auto &c = changes[i];
	auto doc = yyjson_read(body.data(), body.size(), 0);
	auto items = doc ? yyjson_obj_get(yyjson_obj_get(yyjson_doc_get_root(doc), "result"), "items") : nullptr;
	auto item = yyjson_is_arr(items) && yyjson_arr_size(items) == 1 ? yyjson_arr_get(items, 0) : nullptr;
	if (!item) {
		yyjson_doc_free(doc);
		Settle(i, Outcome::UNKNOWN, status, "the answer did not show what IRE did; check by the identifying fields before running it "
		                                    "again");
		return;
	}
	const auto operation = Str(yyjson_obj_get(item, "operation")), sys_id = Str(yyjson_obj_get(item, "sysId"));
	size_t len = 0;
	auto text = yyjson_val_write(item, 0, &len);
	c.ire_result = Redacted(std::string(text ? text : "", len));
	free(text);
	if (c.ire_result.size() > 4000) { // a stub that is still JSON
		c.ire_result = "{\"truncated\":true,\"className\":\"" + JsonEscaped(Str(yyjson_obj_get(item, "className"))) +
		               "\",\"operation\":\"" + JsonEscaped(operation) + "\",\"sysId\":\"" + JsonEscaped(sys_id) + "\"}";
	}
	std::string errors;
	auto list = yyjson_obj_get(item, "errors");
	size_t idx, max;
	yyjson_val *e;
	if (yyjson_is_arr(list)) {
		yyjson_arr_foreach(list, idx, max, e) {
			errors += (errors.empty() ? "" : "; ") + Str(yyjson_obj_get(e, "error")) + ": " + Str(yyjson_obj_get(e, "message"));
		}
	}
	yyjson_doc_free(doc);
	if (!errors.empty()) {
		Settle(i, Outcome::REJECTED, status, "IRE: " + errors);
		return;
	}
	if (operation != "INSERT" && operation != "UPDATE" && operation != "NO_CHANGE") {
		Settle(i, Outcome::UNKNOWN, status, "IRE answered '" + operation + "'; check by the identifying fields before running it again");
		return;
	}
	if (c.op == ChangeOp::UPDATE && (operation == "INSERT" || sys_id != c.sys_id)) {
		Settle(i, Outcome::UNKNOWN, status, "IRE answered " + operation + " of " + sys_id + " for an update of " + c.sys_id +
		                                    ": possibly a duplicate CI; check it before running anything again");
		return;
	}
	c.target_table = c.table;
	c.target_sys_id = sys_id;
	c.transform_status = operation;
	Settle(i, Outcome::APPLIED, status, "");
	c.verification = Verification::UNVERIFIABLE;
}

void Flush::Lost(const std::vector<size_t> &batch, const std::string &cause) {
	for (auto i : batch) {
		Settle(i, Outcome::UNKNOWN, 0,
		       changes[i].route == Route::TABLE ? cause : cause + "; check by the coalesce or identifying fields before running it again");
	}
	if (unknown_cause.empty()) {
		unknown_cause = Redacted(cause);
	}
	Stop("the flush stopped");
}

void Flush::Refused(const std::vector<size_t> &batch, int http_status, const std::string &text) {
	for (auto i : batch) {
		Settle(i, Outcome::SKIPPED, http_status, "not sent: ServiceNow refused the batch request", text);
	}
	refused_text = Redacted(text);
	Stop("the flush stopped");
}

void Flush::NotStarted(const std::string &why) {
	not_started = Redacted(why);
	Stop("COMMIT could not reach ServiceNow");
}

void Flush::Cancel() {
	cancelled = true;
	Stop("COMMIT was cancelled");
}

std::vector<size_t> Flush::Unsettled() const {
	std::vector<size_t> out;
	for (size_t i = 0; i < changes.size(); i++) {
		if (changes[i].status == Outcome::UNKNOWN && changes[i].op != ChangeOp::UPDATE && changes[i].route == Route::TABLE) {
			out.push_back(i);
		}
	}
	return out;
}

void Flush::ReadBack(size_t i, bool exists) {
	auto &c = changes[i];
	const auto cause = c.error_message.empty() ? std::string("the answer was lost") : c.error_message;
	if (c.op == ChangeOp::INSERT) {
		if (exists && c.own_sys_id) {
			c.error_message = cause + "; a record with this sys_id exists, but whether this INSERT created it is not known (the sys_id "
			                          "was given)";
			return;
		}
		c.status = exists ? Outcome::APPLIED : Outcome::REJECTED;
		c.verification = exists ? Verification::UNVERIFIABLE : Verification::NONE;
		c.error_message = cause + (exists ? "; reading the record back found it: it was created"
		                                  : "; reading the record back did not find it: it was not created, or it is hidden from "
		                                    "this user");
	} else {
		c.status = exists ? Outcome::REJECTED : Outcome::APPLIED;
		c.error_message = cause + (exists ? "; reading the record back found it: it still exists"
		                                  : "; reading the record back did not find it: it is gone, or hidden from this user");
	}
}

std::string Flush::ErrorText(bool strict) const {
	size_t applied = 0, rejected = 0, unknown = 0, skipped = 0, different = 0;
	const Change *first_rejected = nullptr, *first_skipped = nullptr;
	for (auto &c : changes) {
		switch (c.status) {
		case Outcome::APPLIED:
			applied++;
			different += c.verification == Verification::DIFFERENT;
			break;
		case Outcome::REJECTED:
			rejected++;
			first_rejected = first_rejected ? first_rejected : &c;
			break;
		case Outcome::UNKNOWN:
			unknown++;
			break;
		default:
			skipped++;
			first_skipped = first_skipped ? first_skipped : &c;
			break;
		}
	}
	const size_t total = changes.size();
	const std::string see = " See servicenow_last_commit().";
	auto first = [](const char *what, const Change &c) {
		return std::string(" First ") + what + ": " + Name(c) + ": " + c.error_message +
		       (c.error_detail.empty() ? std::string() : " (" + c.error_detail + ")") + ".";
	};
	if (unknown) {
		std::vector<std::string> others;
		if (applied) {
			others.push_back(Applied(applied));
		}
		if (rejected) {
			others.push_back(Was(rejected) + " rejected");
		}
		if (skipped) {
			others.push_back(Was(skipped) + " skipped (not sent)");
		}
		return "The outcome of " + Counted(unknown) + " is unknown (" + (unknown_cause.empty() ? "see servicenow_last_commit()" : unknown_cause) +
		       "): check the record" + (unknown == 1 ? "" : "s") + " before retrying." +
		       (others.empty() ? std::string() : " Of the others, " + Listed(others) + ".") + see;
	}
	// every count that is not zero, after the worst outcome
	auto of_all = [&]() {
		std::vector<std::string> parts;
		if (applied) {
			parts.push_back(Applied(applied) + " (ServiceNow has no rollback)");
		}
		if (rejected) {
			parts.push_back(Was(rejected) + " rejected");
		}
		if (skipped) {
			parts.push_back(Was(skipped) + " skipped (not sent)");
		}
		return " Of " + Counted(total) + ", " + Listed(parts) + ".";
	};
	if (!not_started.empty()) {
		return "COMMIT could not reach ServiceNow, so nothing was sent: " + not_started + "." + of_all() + see;
	}
	if (!refused_text.empty()) {
		return "ServiceNow refused the batch request, so the changes in it did not run: " + refused_text + "." + of_all() + see;
	}
	if (cancelled) {
		return "COMMIT was cancelled." + of_all() + see;
	}
	if (rejected) {
		const std::string rest = applied ? Applied(applied) + " (ServiceNow has no rollback)" : std::string("none was applied");
		return "ServiceNow rejected " + std::to_string(rejected) + " of " + Counted(total) + "; " + rest +
		       (skipped ? " and " + Was(skipped) + " skipped (not sent)" : std::string()) + "." + first("rejected", *first_rejected) + see;
	}
	if (skipped) {
		const std::string rest = applied ? Applied(applied) + " (ServiceNow has no rollback)" : std::string("none was applied");
		return std::to_string(skipped) + " of " + Counted(total) + (skipped == 1 ? " was" : " were") + " skipped (not sent); " + rest +
		       "." + first("skipped", *first_skipped) + see;
	}
	size_t ignored = 0; // rows for which every transform map wrote nothing
	for (auto &c : changes) {
		ignored += c.status == Outcome::APPLIED && c.route == Route::IMPORT_SET && c.target_sys_id.empty();
	}
	if (strict && ignored) {
		return "The transform map ignored or skipped " + std::to_string(ignored) + " of " + std::to_string(total) +
		       (total == 1 ? " row" : " rows") + "; nothing was written for " + (ignored == 1 ? "it" : "them") + "." + see;
	}
	if (strict && different) {
		if (total == 1) {
			return "ServiceNow stored the change differently than sent; it stays applied, do not run it again." + see;
		}
		return "ServiceNow stored " + std::to_string(different) + " of " + Counted(total) + " differently than sent; all " +
		       std::to_string(total) + " stay applied, do not run them again." + see;
	}
	return std::string();
}

} // namespace servicenow
} // namespace duckdb
