#include <catch2/catch_test_macros.hpp>
#include "sn_flush.hpp"
#include "yyjson.hpp"

#include <map>

using namespace duckdb::servicenow;
using namespace duckdb_yyjson;

namespace {

std::string Id(int n) {
	char buf[40];
	std::snprintf(buf, sizeof(buf), "%032x", n);
	return buf;
}

Change Update(int record, std::vector<WrittenField> fields = {{"state", "2", Check::EXACT}}) {
	Change c;
	c.table = "incident";
	c.op = ChangeOp::UPDATE;
	c.sys_id = Id(record);
	c.fields = std::move(fields);
	return c;
}

Change Insert(int record, std::vector<std::string> points_to = {}) {
	Change c;
	c.table = "incident";
	c.op = ChangeOp::INSERT;
	c.sys_id = Id(record);
	c.fields = {{"short_description", "new", Check::EXACT}};
	c.points_to = std::move(points_to);
	return c;
}

Change Delete(int record) {
	Change c;
	c.table = "incident";
	c.op = ChangeOp::DELETE;
	c.sys_id = Id(record);
	return c;
}

struct Sub {
	std::string id, method, url, body;
};

std::vector<Sub> Parse(const std::string &request) {
	std::vector<Sub> out;
	auto doc = yyjson_read(request.data(), request.size(), 0);
	REQUIRE(doc);
	auto list = yyjson_obj_get(yyjson_doc_get_root(doc), "rest_requests");
	REQUIRE(yyjson_is_arr(list));
	size_t i, n;
	yyjson_val *r;
	yyjson_arr_foreach(list, i, n, r) {
		Sub s;
		s.id = yyjson_get_str(yyjson_obj_get(r, "id"));
		s.method = yyjson_get_str(yyjson_obj_get(r, "method"));
		s.url = yyjson_get_str(yyjson_obj_get(r, "url"));
		auto body = yyjson_obj_get(r, "body");
		if (body && yyjson_get_len(body)) {
			REQUIRE(Base64Decode(yyjson_get_str(body), s.body));
		}
		out.push_back(s);
	}
	yyjson_doc_free(doc);
	return out;
}

//! A Batch API answer: id -> (status, body); `unserviced` ids.
std::string Answer(const std::vector<std::pair<std::string, std::pair<int, std::string>>> &served,
                   const std::vector<std::string> &unserviced = {}) {
	std::string s = R"({"batch_request_id":"1","serviced_requests":[)";
	for (size_t i = 0; i < served.size(); i++) {
		s += (i ? "," : "") + std::string(R"({"id":")") + served[i].first + R"(","status_code":)" +
		     std::to_string(served[i].second.first) + R"(,"body":")" + Base64Encode(served[i].second.second) + R"("})";
	}
	s += R"(],"unserviced_requests":[)";
	for (size_t i = 0; i < unserviced.size(); i++) {
		s += (i ? "," : "") + std::string("\"") + unserviced[i] + "\"";
	}
	return s + "]}";
}

std::string Echo(const std::string &sys_id, const std::string &more = "") {
	return R"({"result":{"sys_id":")" + sys_id + "\"" + more + "}}";
}

//! Answers every sub-request of the batch with 200 and the echo of what it sent.
std::string AllApplied(const std::vector<Sub> &subs, const std::vector<Change> &all, const std::vector<size_t> &batch) {
	std::vector<std::pair<std::string, std::pair<int, std::string>>> served;
	for (size_t k = 0; k < subs.size(); k++) {
		auto &c = all[batch[k]];
		std::string more;
		for (auto &f : c.fields) {
			more += ",\"" + f.name + "\":\"" + f.value + "\"";
		}
		served.push_back({subs[k].id, {c.op == ChangeOp::DELETE ? 204 : 200, c.op == ChangeOp::DELETE ? "" : Echo(c.sys_id, more)}});
	}
	return Answer(served);
}

} // namespace

TEST_CASE("base64", "[flush]") {
	REQUIRE(Base64Encode("") == "");
	REQUIRE(Base64Encode("f") == "Zg==");
	REQUIRE(Base64Encode("fo") == "Zm8=");
	REQUIRE(Base64Encode("foo") == "Zm9v");
	REQUIRE(Base64Encode("{\"a\":\"\xc3\xa4\"}") == "eyJhIjoiw6QifQ==");
	std::string out;
	REQUIRE(Base64Decode("Zm9vYg==", out));
	REQUIRE(out == "foob");
	REQUIRE_FALSE(Base64Decode("Zm9v!", out));
	REQUIRE_FALSE(Base64Decode("Zm9", out));
}

TEST_CASE("one sub-request per change, with the fields named and nothing else", "[flush]") {
	std::vector<Change> changes = {Insert(1), Update(2), Delete(3)};
	changes[0].fields.push_back({"caller_id", "", Check::EXACT});
	Flush flush(changes, FlushLimits());
	std::vector<size_t> batch;
	std::string request;
	REQUIRE(flush.Next(batch, request));
	REQUIRE(batch == std::vector<size_t> {0, 1, 2});
	auto subs = Parse(request);
	REQUIRE(subs.size() == 3);
	REQUIRE(subs[0].method == "POST");
	REQUIRE(subs[0].url == "/api/now/table/incident?sysparm_fields=sys_id,short_description,caller_id&sysparm_input_display_value=false&sysparm_exclude_reference_link=true");
	REQUIRE(subs[0].body == R"({"sys_id":")" + Id(1) + R"(","short_description":"new","caller_id":""})");
	REQUIRE(subs[1].method == "PATCH");
	REQUIRE(subs[1].url == "/api/now/table/incident/" + Id(2) + "?sysparm_fields=sys_id,state&sysparm_input_display_value=false&sysparm_exclude_reference_link=true");
	REQUIRE(subs[1].body == R"({"state":"2"})");
	REQUIRE(subs[2].method == "DELETE");
	REQUIRE(subs[2].url == "/api/now/table/incident/" + Id(3));
	REQUIRE(subs[2].body.empty());
	REQUIRE(subs[0].id != subs[1].id);
	flush.Answered(batch, AllApplied(subs, changes, batch));
	REQUIRE_FALSE(flush.Next(batch, request));
	for (auto &c : flush.Changes()) {
		REQUIRE(c.status == Outcome::APPLIED);
	}
	REQUIRE(flush.Changes()[0].verification == Verification::MATCHED);
	REQUIRE(flush.Changes()[2].verification == Verification::NONE);
	REQUIRE(flush.ErrorText(true).empty());
}

TEST_CASE("a batch is a prefix, cut by size, bytes, the same record, and a child of an INSERT in it", "[flush]") {
	SECTION("size") {
		std::vector<Change> changes;
		for (int i = 0; i < 7; i++) {
			changes.push_back(Update(i));
		}
		FlushLimits limits;
		limits.batch_size = 3;
		Flush flush(changes, limits);
		std::vector<size_t> batch;
		std::string request;
		REQUIRE(flush.Next(batch, request));
		REQUIRE(batch == std::vector<size_t> {0, 1, 2});
		flush.Answered(batch, AllApplied(Parse(request), changes, batch));
		REQUIRE(flush.Next(batch, request));
		REQUIRE(batch == std::vector<size_t> {3, 4, 5});
	}
	SECTION("bytes") {
		std::vector<Change> changes = {Update(1, {{"description", std::string(1000, 'x'), Check::EXACT}}), Update(2), Update(3)};
		FlushLimits limits;
		limits.max_bytes = 2000;
		Flush flush(changes, limits);
		std::vector<size_t> batch;
		std::string request;
		REQUIRE(flush.Next(batch, request));
		REQUIRE(batch == std::vector<size_t> {0});
		flush.Answered(batch, AllApplied(Parse(request), changes, batch));
		REQUIRE(flush.Next(batch, request));
		REQUIRE(batch == std::vector<size_t> {1, 2});
	}
	SECTION("the same record twice") {
		std::vector<Change> changes = {Update(1), Update(2), Update(1), Update(3)};
		Flush flush(changes, FlushLimits());
		std::vector<size_t> batch;
		std::string request;
		REQUIRE(flush.Next(batch, request));
		REQUIRE(batch == std::vector<size_t> {0, 1});
		flush.Answered(batch, AllApplied(Parse(request), changes, batch));
		REQUIRE(flush.Next(batch, request));
		REQUIRE(batch == std::vector<size_t> {2, 3});
	}
	SECTION("a child of an INSERT in the batch") {
		std::vector<Change> changes = {Insert(1), Update(2), Insert(3, {Id(1)}), Update(4, {{"parent", Id(9), Check::EXACT}})};
		changes[3].points_to = {Id(9)}; // an existing record: no cut
		Flush flush(changes, FlushLimits());
		std::vector<size_t> batch;
		std::string request;
		REQUIRE(flush.Next(batch, request));
		REQUIRE(batch == std::vector<size_t> {0, 1});
		flush.Answered(batch, AllApplied(Parse(request), changes, batch));
		REQUIRE(flush.Next(batch, request));
		REQUIRE(batch == std::vector<size_t> {2, 3});
	}
}

TEST_CASE("a rejected change: its record's later changes and the children of a rejected INSERT are skipped", "[flush]") {
	std::vector<Change> changes = {Insert(1), Update(2), Update(2), Insert(3, {Id(1)}), Update(4)};
	Flush flush(changes, FlushLimits());
	std::vector<size_t> batch;
	std::string request;
	REQUIRE(flush.Next(batch, request));
	REQUIRE(batch == std::vector<size_t> {0, 1});
	auto subs = Parse(request);
	flush.Answered(batch, Answer({{subs[0].id, {403, R"x({"error":{"message":"Operation Failed","detail":"Error during insert of incident (Caller is mandatory)"},"status":"failure"})x"}},
	                              {subs[1].id, {400, R"({"error":{"message":"Invalid state","detail":null},"status":"failure"})"}}}));
	REQUIRE(flush.Next(batch, request));
	REQUIRE(batch == std::vector<size_t> {4});
	flush.Answered(batch, AllApplied(Parse(request), changes, batch));
	REQUIRE_FALSE(flush.Next(batch, request));
	auto &c = flush.Changes();
	REQUIRE(c[0].status == Outcome::REJECTED);
	REQUIRE(c[0].http_status == 403);
	REQUIRE(c[0].error_message == "Operation Failed");
	REQUIRE(c[0].error_detail == "Error during insert of incident (Caller is mandatory)");
	REQUIRE(c[2].status == Outcome::SKIPPED);
	REQUIRE(c[2].error_message == "not sent: an earlier change of this record was not applied");
	REQUIRE(c[3].status == Outcome::SKIPPED);
	REQUIRE(c[3].error_message == "not sent: it points to incident " + Id(1) + ", whose INSERT was not applied");
	REQUIRE(c[4].status == Outcome::APPLIED);
	REQUIRE(flush.ErrorText(false) ==
	        "ServiceNow rejected 2 of 5 changes; 1 was applied and stays applied (ServiceNow has no rollback) and 2 were skipped "
	        "(not sent). First rejected: insert into incident " + Id(1) +
	        ": Operation Failed (Error during insert of incident (Caller is mandatory)). See servicenow_last_commit().");
}

TEST_CASE("the documented text when only rejections", "[flush]") {
	std::vector<Change> changes;
	for (int i = 0; i < 50; i++) {
		changes.push_back(Update(i));
	}
	Flush flush(changes, FlushLimits());
	std::vector<size_t> batch;
	std::string request;
	REQUIRE(flush.Next(batch, request));
	auto subs = Parse(request);
	std::vector<std::pair<std::string, std::pair<int, std::string>>> served;
	for (size_t k = 0; k < subs.size(); k++) {
		if (k < 13) {
			served.push_back({subs[k].id, {403, R"({"error":{"message":"Operation Failed","detail":"Assignment group is mandatory"},"status":"failure"})"}});
		} else {
			served.push_back({subs[k].id, {200, Echo(changes[batch[k]].sys_id, R"(,"state":"2")")}});
		}
	}
	flush.Answered(batch, Answer(served));
	REQUIRE_FALSE(flush.Next(batch, request));
	REQUIRE(flush.ErrorText(false) == "ServiceNow rejected 13 of 50 changes; 37 were applied and stay applied (ServiceNow has no rollback). "
	                                  "First rejected: update of incident " + Id(0) +
	                                  ": Operation Failed (Assignment group is mandatory). See servicenow_last_commit().");
}

TEST_CASE("not run: 429 and unserviced go back to the head, the batch halves, the re-sends are capped", "[flush]") {
	std::vector<Change> changes = {Update(1), Update(2), Update(3), Update(1), Update(4)};
	FlushLimits limits;
	limits.batch_size = 4;
	limits.max_resends = 2;
	Flush flush(changes, limits);
	std::vector<size_t> batch;
	std::string request;
	REQUIRE(flush.Next(batch, request));
	REQUIRE(batch == std::vector<size_t> {0, 1, 2});
	auto subs = Parse(request);
	flush.Answered(batch, Answer({{subs[0].id, {429, R"({"error":{"message":"Too many requests"}})"}},
	                              {subs[1].id, {200, Echo(Id(2), R"(,"state":"2")")}}},
	                             {subs[2].id}));
	// the two not run come first, before the second change of record 1; batch size 2 now
	REQUIRE(flush.Next(batch, request));
	REQUIRE(batch == std::vector<size_t> {0, 2});
	subs = Parse(request);
	flush.Answered(batch, Answer({{subs[1].id, {200, Echo(Id(3), R"(,"state":"2")")}}}, {subs[0].id}));
	REQUIRE(flush.Next(batch, request));
	REQUIRE(batch == std::vector<size_t> {0});
	subs = Parse(request);
	flush.Answered(batch, Answer({}, {subs[0].id}));
	// three times not run: given up, and record 1's next change follows it
	REQUIRE(flush.Next(batch, request));
	REQUIRE(batch == std::vector<size_t> {4});
	flush.Answered(batch, AllApplied(Parse(request), changes, batch));
	REQUIRE_FALSE(flush.Next(batch, request));
	auto &c = flush.Changes();
	REQUIRE(c[0].status == Outcome::SKIPPED);
	REQUIRE(c[0].error_message == "not sent: ServiceNow did not run it in 3 attempts (rate limit or the batch's time limit)");
	REQUIRE(c[1].status == Outcome::APPLIED);
	REQUIRE(c[2].status == Outcome::APPLIED);
	REQUIRE(c[3].status == Outcome::SKIPPED);
	REQUIRE(c[4].status == Outcome::APPLIED);
	REQUIRE(flush.ErrorText(false) == "2 of 5 changes were skipped (not sent); 3 were applied and stay applied (ServiceNow has no "
	                                  "rollback). First skipped: update of incident " + Id(1) + ": not sent: ServiceNow did not run it "
	                                  "in 3 attempts (rate limit or the batch's time limit). See servicenow_last_commit().");
}

TEST_CASE("fail-closed: what the answer does not account for is unknown", "[flush]") {
	std::vector<Change> changes = {Update(1), Update(2), Update(3), Update(4), Insert(5), Update(6)};
	Flush flush(changes, FlushLimits());
	std::vector<size_t> batch;
	std::string request;
	REQUIRE(flush.Next(batch, request));
	REQUIRE(batch.size() == 6);
	auto subs = Parse(request);
	flush.Answered(batch, Answer({{subs[0].id, {200, Echo(Id(1), R"(,"state":"2")")}},
	                              {subs[0].id, {200, Echo(Id(1), R"(,"state":"2")")}}, // twice
	                              {subs[2].id, {200, Echo(Id(3), R"(,"state":"2")")}}, // also unserviced
	                              {subs[3].id, {500, R"({"error":{"message":"Script error"}})"}},
	                              {subs[4].id, {201, R"({"result":{}})"}},             // no sys_id echoed
	                              {"nobody", {200, "{}"}}},
	                             {subs[2].id}));
	// subs[1] and subs[5] are missing
	REQUIRE_FALSE(flush.Next(batch, request));
	for (auto &c : flush.Changes()) {
		INFO(c.sys_id);
		REQUIRE(c.status == Outcome::UNKNOWN);
	}
	REQUIRE(flush.Changes()[3].http_status == 500);
	REQUIRE(flush.Changes()[3].error_message == "ServiceNow answered 500: Script error");
	REQUIRE(flush.Changes()[1].error_message == "the answer did not account for it");
	REQUIRE(flush.Changes()[4].error_message == "the answer did not show the record");
	REQUIRE(flush.Unsettled() == std::vector<size_t> {4});
}

TEST_CASE("a lost batch call stops the flush; settled by reading back INSERT and DELETE", "[flush]") {
	std::vector<Change> changes = {Insert(1), Delete(2), Update(3), Update(4), Insert(5)};
	FlushLimits limits;
	limits.batch_size = 3;
	Flush flush(changes, limits);
	std::vector<size_t> batch;
	std::string request;
	REQUIRE(flush.Next(batch, request));
	flush.Lost(batch, "connection lost during flush");
	REQUIRE_FALSE(flush.Next(batch, request));
	auto &c = flush.Changes();
	REQUIRE(c[0].status == Outcome::UNKNOWN);
	REQUIRE(c[2].status == Outcome::UNKNOWN);
	REQUIRE(c[3].status == Outcome::SKIPPED);
	REQUIRE(c[3].error_message == "not sent: the flush stopped");
	REQUIRE(c[4].status == Outcome::SKIPPED);
	REQUIRE(flush.ErrorText(false) == "The outcome of 3 changes is unknown (connection lost during flush): check the records before "
	                                  "retrying. Of the others, 2 were skipped (not sent). See servicenow_last_commit().");
	REQUIRE(flush.Unsettled() == std::vector<size_t> {0, 1});
	flush.ReadBack(0, true);
	flush.ReadBack(1, true);
	REQUIRE(c[0].status == Outcome::APPLIED);
	REQUIRE(c[0].error_message == "connection lost during flush; reading the record back found it: it was created");
	REQUIRE(c[1].status == Outcome::REJECTED);
	REQUIRE(c[1].error_message == "connection lost during flush; reading the record back found it: it still exists");
	REQUIRE(flush.ErrorText(false) == "The outcome of 1 change is unknown (connection lost during flush): check the record before "
	                                  "retrying. Of the others, 1 was applied and stays applied, 1 was rejected and 2 were skipped "
	                                  "(not sent). See servicenow_last_commit().");
}

TEST_CASE("a read-back settles only what it can tell", "[flush]") {
	std::vector<Change> changes = {Insert(1), Insert(2), Insert(3), Delete(4)};
	changes[2].own_sys_id = true; // given by the user: it may have existed before
	Flush flush(changes, FlushLimits());
	std::vector<size_t> batch;
	std::string request;
	REQUIRE(flush.Next(batch, request));
	flush.Lost(batch, "connection lost during flush");
	flush.ReadBack(0, true);
	flush.ReadBack(1, false);
	flush.ReadBack(2, true);
	flush.ReadBack(3, false);
	auto &c = flush.Changes();
	REQUIRE(c[0].status == Outcome::APPLIED);
	REQUIRE(c[1].status == Outcome::REJECTED);
	REQUIRE(c[1].error_message == "connection lost during flush; reading the record back did not find it: it was not created, or "
	                              "it is hidden from this user");
	REQUIRE(c[2].status == Outcome::UNKNOWN);
	REQUIRE(c[2].error_message == "connection lost during flush; a record with this sys_id exists, but whether this INSERT created "
	                              "it is not known (the sys_id was given)");
	REQUIRE(c[3].status == Outcome::APPLIED);
	REQUIRE(c[3].error_message == "connection lost during flush; reading the record back did not find it: it is gone, or hidden "
	                              "from this user");
}

TEST_CASE("a refused batch call ran nothing", "[flush]") {
	std::vector<Change> changes = {Update(1), Update(2)};
	Flush flush(changes, FlushLimits());
	std::vector<size_t> batch;
	std::string request;
	REQUIRE(flush.Next(batch, request));
	flush.Refused(batch, 403, "ServiceNow 403 on POST /api/now/v1/batch: Insufficient rights");
	REQUIRE_FALSE(flush.Next(batch, request));
	REQUIRE(flush.Changes()[0].status == Outcome::SKIPPED);
	REQUIRE(flush.Changes()[0].http_status == 403);
	REQUIRE(flush.ErrorText(false) == "ServiceNow refused the batch request, so the changes in it did not run: ServiceNow 403 on POST "
	                                  "/api/now/v1/batch: Insufficient rights. Of 2 changes, 2 were skipped (not sent). See "
	                                  "servicenow_last_commit().");
}

TEST_CASE("cancelled between batches", "[flush]") {
	std::vector<Change> changes = {Update(1), Update(2), Update(3)};
	FlushLimits limits;
	limits.batch_size = 1;
	Flush flush(changes, limits);
	std::vector<size_t> batch;
	std::string request;
	REQUIRE(flush.Next(batch, request));
	flush.Answered(batch, AllApplied(Parse(request), changes, batch));
	flush.Cancel();
	REQUIRE_FALSE(flush.Next(batch, request));
	REQUIRE(flush.Changes()[1].error_message == "not sent: COMMIT was cancelled");
	REQUIRE(flush.ErrorText(false) == "COMMIT was cancelled. Of 3 changes, 1 was applied and stays applied (ServiceNow has no "
	                                  "rollback) and 2 were skipped (not sent). See servicenow_last_commit().");
}

TEST_CASE("verification of what the instance stored", "[flush]") {
	std::vector<Change> changes = {
	    Update(1, {{"priority", "1", Check::EXACT}, {"impact", "1", Check::EXACT}}),
	    Update(2, {{"short_description", "x", Check::EXACT}, {"work_notes", "taken over", Check::NONE}}),
	    Update(3, {{"business_duration", "1970-01-01 02:00:00", Check::EXACT}, {"cost", "2.5", Check::NUMBER}}),
	    Update(4, {{"short_description", "y", Check::EXACT}})};
	Flush flush(changes, FlushLimits(), [](const std::string &s) {
		auto out = s;
		auto at = out.find("secret");
		return at == std::string::npos ? out : out.replace(at, 6, "***");
	});
	std::vector<size_t> batch;
	std::string request;
	REQUIRE(flush.Next(batch, request));
	auto subs = Parse(request);
	flush.Answered(batch, Answer({{subs[0].id, {200, Echo(Id(1), R"(,"priority":"4","impact":"1")")}},
	                              {subs[1].id, {200, Echo(Id(2), R"(,"short_description":"x","work_notes":"")")}},
	                              {subs[2].id, {200, Echo(Id(3), R"(,"business_duration":"1970-01-01 02:00:00","cost":"2.50")")}},
	                              {subs[3].id, {200, Echo(Id(4), R"(,"short_description":"secret")")}}}));
	auto &c = flush.Changes();
	REQUIRE(c[0].status == Outcome::APPLIED);
	REQUIRE(c[0].verification == Verification::DIFFERENT);
	REQUIRE(c[0].error_message == "ServiceNow stored a different value for priority: a business rule, a calculated field or a field "
	                              "ACL decided");
	REQUIRE(c[0].error_detail == R"([{"field":"priority","sent":"1","stored":"4"}])");
	REQUIRE(c[1].verification == Verification::UNVERIFIABLE);
	REQUIRE(c[1].error_message.empty());
	REQUIRE(c[2].verification == Verification::MATCHED);
	REQUIRE(c[3].verification == Verification::DIFFERENT);
	REQUIRE(c[3].error_detail == R"([{"field":"short_description","sent":"y","stored":"***"}])");
	REQUIRE(flush.ErrorText(false).empty());
	REQUIRE(flush.ErrorText(true) == "ServiceNow stored 2 of 4 changes differently than sent; all 4 stay applied, do not run them "
	                                 "again. See servicenow_last_commit().");
}

TEST_CASE("texts for one change and for none applied", "[flush]") {
	SECTION("all rejected") {
		std::vector<Change> changes = {Update(1), Update(2)};
		Flush flush(changes, FlushLimits());
		std::vector<size_t> batch;
		std::string request;
		REQUIRE(flush.Next(batch, request));
		auto subs = Parse(request);
		flush.Answered(batch, Answer({{subs[0].id, {403, R"({"error":{"message":"Operation Failed"}})"}},
		                              {subs[1].id, {403, R"({"error":{"message":"Operation Failed"}})"}}}));
		REQUIRE(flush.ErrorText(false) == "ServiceNow rejected 2 of 2 changes; none was applied. First rejected: update of incident " +
		                                      Id(1) + ": Operation Failed. See servicenow_last_commit().");
	}
	SECTION("a 500, then read back: not created") {
		std::vector<Change> changes = {Insert(1)};
		Flush flush(changes, FlushLimits());
		std::vector<size_t> batch;
		std::string request;
		REQUIRE(flush.Next(batch, request));
		flush.Lost(batch, "ServiceNow answered 500: Internal error");
		flush.ReadBack(0, false);
		REQUIRE(flush.Changes()[0].status == Outcome::REJECTED);
		REQUIRE(flush.ErrorText(false) == "ServiceNow rejected 1 of 1 change; none was applied. First rejected: insert into incident " +
		                                      Id(1) + ": ServiceNow answered 500: Internal error; reading the record back did not "
		                                      "find it: it was not created, or it is hidden from this user. See servicenow_last_commit().");
	}
	SECTION("strict, one change") {
		std::vector<Change> changes = {Update(1, {{"priority", "1", Check::EXACT}})};
		Flush flush(changes, FlushLimits());
		std::vector<size_t> batch;
		std::string request;
		REQUIRE(flush.Next(batch, request));
		flush.Answered(batch, Answer({{Parse(request)[0].id, {200, Echo(Id(1), R"(,"priority":"4")")}}}));
		REQUIRE(flush.ErrorText(true) == "ServiceNow stored the change differently than sent; it stays applied, do not run it again. "
		                                 "See servicenow_last_commit().");
	}
}

TEST_CASE("combined outcomes are all counted", "[flush]") {
	SECTION("refused after an applied and a rejected batch") {
		std::vector<Change> changes = {Update(1), Update(2), Update(3)};
		FlushLimits limits;
		limits.batch_size = 1;
		Flush flush(changes, limits);
		std::vector<size_t> batch;
		std::string request;
		REQUIRE(flush.Next(batch, request));
		flush.Answered(batch, AllApplied(Parse(request), changes, batch));
		REQUIRE(flush.Next(batch, request));
		flush.Answered(batch, Answer({{Parse(request)[0].id, {403, R"({"error":{"message":"Operation Failed"}})"}}}));
		REQUIRE(flush.Next(batch, request));
		flush.Refused(batch, 413, "ServiceNow 413 on POST /api/now/v1/batch: too large");
		REQUIRE(flush.ErrorText(false) == "ServiceNow refused the batch request, so the changes in it did not run: ServiceNow 413 on "
		                                  "POST /api/now/v1/batch: too large. Of 3 changes, 1 was applied and stays applied (ServiceNow "
		                                  "has no rollback), 1 was rejected and 1 was skipped (not sent). See servicenow_last_commit().");
	}
	SECTION("skipped only, nothing applied") {
		std::vector<Change> changes = {Update(1)};
		FlushLimits limits;
		limits.max_resends = 0;
		Flush flush(changes, limits);
		std::vector<size_t> batch;
		std::string request;
		REQUIRE(flush.Next(batch, request));
		flush.Answered(batch, Answer({}, {Parse(request)[0].id}));
		REQUIRE(flush.ErrorText(false) == "1 of 1 change was skipped (not sent); none was applied. First skipped: update of incident " +
		                                      Id(1) + ": not sent: ServiceNow did not run it in 1 attempt (rate limit or the batch's "
		                                      "time limit). See servicenow_last_commit().");
	}
	SECTION("cancelled after a rejection") {
		std::vector<Change> changes = {Update(1), Update(2)};
		FlushLimits limits;
		limits.batch_size = 1;
		Flush flush(changes, limits);
		std::vector<size_t> batch;
		std::string request;
		REQUIRE(flush.Next(batch, request));
		flush.Answered(batch, Answer({{Parse(request)[0].id, {403, R"({"error":{"message":"Operation Failed"}})"}}}));
		flush.Cancel();
		REQUIRE(flush.ErrorText(false) == "COMMIT was cancelled. Of 2 changes, 1 was rejected and 1 was skipped (not sent). See "
		                                  "servicenow_last_commit().");
	}
	SECTION("the cause of a lost batch is redacted") {
		std::vector<Change> changes = {Update(1)};
		Flush flush(changes, FlushLimits(), [](const std::string &t) {
			auto out = t;
			auto at = out.find("hunter2");
			return at == std::string::npos ? out : out.replace(at, 7, "***");
		});
		std::vector<size_t> batch;
		std::string request;
		REQUIRE(flush.Next(batch, request));
		flush.Lost(batch, "connection lost during flush: proxy http://u:hunter2@proxy refused");
		REQUIRE(flush.ErrorText(false).find("hunter2") == std::string::npos);
	}
}

TEST_CASE("COMMIT could not start", "[flush]") {
	std::vector<Change> changes = {Update(1), Update(2)};
	Flush flush(changes, FlushLimits());
	flush.NotStarted("http:// is allowed only for 127.0.0.1 with servicenow_allow_insecure_loopback");
	std::vector<size_t> batch;
	std::string request;
	REQUIRE_FALSE(flush.Next(batch, request));
	REQUIRE(flush.Changes()[0].status == Outcome::SKIPPED);
	REQUIRE(flush.Changes()[0].error_message == "not sent: COMMIT could not reach ServiceNow");
	REQUIRE(flush.ErrorText(false) == "COMMIT could not reach ServiceNow, so nothing was sent: http:// is allowed only for 127.0.0.1 "
	                                  "with servicenow_allow_insecure_loopback. Of 2 changes, 2 were skipped (not sent). See "
	                                  "servicenow_last_commit().");
}

TEST_CASE("integers are compared exactly, also beyond 2^53", "[flush]") {
	std::vector<Change> changes = {Update(1, {{"big", "9007199254740993", Check::INTEGER}}),
	                               Update(2, {{"n", "7", Check::INTEGER}})};
	Flush flush(changes, FlushLimits());
	std::vector<size_t> batch;
	std::string request;
	REQUIRE(flush.Next(batch, request));
	auto subs = Parse(request);
	flush.Answered(batch, Answer({{subs[0].id, {200, Echo(Id(1), R"(,"big":"9007199254740992")")}},
	                              {subs[1].id, {200, Echo(Id(2), R"(,"n":"07")")}}}));
	REQUIRE(flush.Changes()[0].verification == Verification::DIFFERENT);
	REQUIRE(flush.Changes()[1].verification == Verification::MATCHED);
}

TEST_CASE("the whole request counts against the byte limit; a change too large on its own is not sent", "[flush]") {
	std::vector<Change> changes;
	for (int i = 0; i < 10; i++) {
		changes.push_back(Update(i, {{"description", std::string(300, 'x'), Check::EXACT}}));
	}
	changes.push_back(Update(20, {{"description", std::string(5000, 'y'), Check::EXACT}}));
	changes.push_back(Update(21));
	FlushLimits limits;
	limits.max_bytes = 3000;
	Flush flush(changes, limits);
	std::vector<size_t> batch;
	std::string request;
	while (flush.Next(batch, request)) {
		REQUIRE(request.size() <= limits.max_bytes);
		flush.Answered(batch, AllApplied(Parse(request), changes, batch));
	}
	REQUIRE(flush.Changes()[10].status == Outcome::SKIPPED);
	REQUIRE(flush.Changes()[10].error_message == "not sent: one request cannot carry this change (more than 3,000 bytes)");
	REQUIRE(flush.Changes()[11].status == Outcome::APPLIED);
}

TEST_CASE("an answer that is not JSON is a lost batch", "[flush]") {
	std::vector<Change> changes = {Update(1)};
	Flush flush(changes, FlushLimits());
	std::vector<size_t> batch;
	std::string request;
	REQUIRE(flush.Next(batch, request));
	flush.Answered(batch, "<html>maintenance</html>");
	REQUIRE(flush.Changes()[0].status == Outcome::UNKNOWN);
	REQUIRE(flush.ErrorText(false) == "The outcome of 1 change is unknown (the answer to the batch request was not JSON): check the "
	                                  "record before retrying. See servicenow_last_commit().");
}

namespace {

Change Staged(int n, std::string correlation) {
	Change c;
	c.table = "u_imp_duckdb_incident";
	c.op = ChangeOp::INSERT;
	c.route = Route::IMPORT_SET;
	c.fields = {{"u_correlation_id", correlation, Check::NONE}, {"u_short_description", "from SAP " + std::to_string(n), Check::NONE}};
	return c;
}

Change Ci(const std::string &name, ChangeOp op = ChangeOp::INSERT, const std::string &sys_id = "") {
	Change c;
	c.table = "cmdb_ci_computer";
	c.op = op;
	c.route = Route::IRE;
	c.data_source = "DuckDB";
	c.sys_id = sys_id;
	c.fields = {{"name", name, Check::NONE}, {"ram", "8192", Check::NONE}};
	return c;
}

std::string Imported(const std::string &status, const std::string &sys_id, const std::string &extra = "") {
	return R"({"import_set":"ISET0010001","staging_table":"u_imp_duckdb_incident","result":[{"transform_map":"DuckDB incident","table":"incident","display_name":"number","display_value":"INC0010099","status":")" +
	       status + R"(","sys_id":")" + sys_id + "\"" + extra + "}]}";
}

std::string Reconciled(const std::string &operation, const std::string &sys_id, const std::string &errors = "") {
	return R"({"result":{"items":[{"className":"cmdb_ci_computer","operation":")" + operation + R"(","sysId":")" + sys_id +
	       R"(","errorCount":)" + (errors.empty() ? "0" : "1") + (errors.empty() ? "" : R"(,"errors":)" + errors) + "}]}}";
}

} // namespace

TEST_CASE("import-set and IRE changes: their own requests, one per batch", "[flush][governed]") {
	std::vector<Change> changes = {Staged(1, "PO-1"), Staged(2, "PO-2"), Ci("duckdb-sn-test-pc1"), Update(5)};
	Flush flush(changes, FlushLimits());
	std::vector<size_t> batch;
	std::string request;
	REQUIRE(flush.Next(batch, request));
	REQUIRE(batch == std::vector<size_t> {0});
	auto subs = Parse(request);
	REQUIRE(subs[0].method == "POST");
	REQUIRE(subs[0].url == "/api/now/import/u_imp_duckdb_incident");
	REQUIRE(subs[0].body == R"({"u_correlation_id":"PO-1","u_short_description":"from SAP 1"})");
	flush.Answered(batch, Answer({{subs[0].id, {201, Imported("inserted", Id(91))}}}));
	REQUIRE(flush.Next(batch, request));
	REQUIRE(batch == std::vector<size_t> {1});
	flush.Answered(batch, Answer({{Parse(request)[0].id, {201, Imported("updated", Id(91))}}}));
	REQUIRE(flush.Next(batch, request));
	REQUIRE(batch == std::vector<size_t> {2});
	subs = Parse(request);
	REQUIRE(subs[0].url == "/api/now/identifyreconcile?sysparm_data_source=DuckDB");
	REQUIRE(subs[0].body == R"({"items":[{"className":"cmdb_ci_computer","values":{"name":"duckdb-sn-test-pc1","ram":"8192"}}]})");
	flush.Answered(batch, Answer({{subs[0].id, {200, Reconciled("INSERT", Id(92))}}}));
	REQUIRE(flush.Next(batch, request));
	REQUIRE(batch == std::vector<size_t> {3});
	flush.Answered(batch, AllApplied(Parse(request), changes, batch));
	auto &c = flush.Changes();
	REQUIRE(c[0].status == Outcome::APPLIED);
	REQUIRE(c[0].transform_status == "inserted");
	REQUIRE(c[0].target_table == "incident");
	REQUIRE(c[0].target_sys_id == Id(91));
	REQUIRE(c[0].verification == Verification::UNVERIFIABLE);
	REQUIRE(c[1].transform_status == "updated");
	REQUIRE(c[2].status == Outcome::APPLIED);
	REQUIRE(c[2].target_sys_id == Id(92));
	REQUIRE(c[2].ire_result.find("\"operation\":\"INSERT\"") != std::string::npos);
	REQUIRE(flush.ErrorText(true).empty());
}

TEST_CASE("governed outcomes: errors, ignored rows, an IRE update that hits another CI", "[flush][governed]") {
	SECTION("a transform error is a rejection; an ignored row counts") {
		std::vector<Change> changes = {Staged(1, "PO-1"), Staged(2, "PO-2")};
		Flush flush(changes, FlushLimits());
		std::vector<size_t> batch;
		std::string request;
		REQUIRE(flush.Next(batch, request));
		flush.Answered(batch, Answer({{Parse(request)[0].id, {201, Imported("error", "", R"(,"error_message":"Caller is mandatory")")}}}));
		REQUIRE(flush.Next(batch, request));
		flush.Answered(batch, Answer({{Parse(request)[0].id, {201, Imported("ignored", "", R"(,"status_message":"No field values changed")")}}}));
		auto &c = flush.Changes();
		REQUIRE(c[0].status == Outcome::REJECTED);
		REQUIRE(c[0].error_message == "the transform map DuckDB incident: Caller is mandatory");
		REQUIRE(c[1].status == Outcome::APPLIED);
		REQUIRE(c[1].transform_status == "ignored");
		REQUIRE(flush.ErrorText(false) == "ServiceNow rejected 1 of 2 changes; 1 was applied and stays applied (ServiceNow has no "
		                                  "rollback). First rejected: insert into u_imp_duckdb_incident: the transform map DuckDB "
		                                  "incident: Caller is mandatory. See servicenow_last_commit().");
	}
	SECTION("ignored rows fail COMMIT only when strict") {
		std::vector<Change> changes = {Staged(1, "PO-1")};
		Flush flush(changes, FlushLimits());
		std::vector<size_t> batch;
		std::string request;
		REQUIRE(flush.Next(batch, request));
		flush.Answered(batch, Answer({{Parse(request)[0].id, {201, Imported("skipped", "")}}}));
		REQUIRE(flush.ErrorText(false).empty());
		REQUIRE(flush.ErrorText(true) == "The transform map ignored or skipped 1 of 1 row; nothing was written for it. See "
		                                 "servicenow_last_commit().");
	}
	SECTION("IRE errors") {
		std::vector<Change> changes = {Ci("x")};
		Flush flush(changes, FlushLimits());
		std::vector<size_t> batch;
		std::string request;
		REQUIRE(flush.Next(batch, request));
		flush.Answered(batch, Answer({{Parse(request)[0].id, {200, Reconciled("NO_CHANGE", "Unknown",
		    R"([{"error":"MISSING_MATCHING_ATTRIBUTES","message":"In payload no values for any identifier entry"},{"error":"ABANDONED","message":"Abandoning"}])")}}}));
		REQUIRE(flush.Changes()[0].status == Outcome::REJECTED);
		REQUIRE(flush.Changes()[0].error_message == "IRE: MISSING_MATCHING_ATTRIBUTES: In payload no values for any identifier entry; "
		                                            "ABANDONED: Abandoning");
	}
	SECTION("an IRE update that created a CI or found another one is unknown, and stops the flush") {
		std::vector<Change> changes = {Ci("pc", ChangeOp::UPDATE, Id(7)), Ci("pc2", ChangeOp::UPDATE, Id(8))};
		Flush flush(changes, FlushLimits());
		std::vector<size_t> batch;
		std::string request;
		REQUIRE(flush.Next(batch, request));
		REQUIRE(Parse(request)[0].body ==
		        R"({"items":[{"className":"cmdb_ci_computer","values":{"sys_id":")" + Id(7) + R"(","name":"pc","ram":"8192"}}]})");
		flush.Answered(batch, Answer({{Parse(request)[0].id, {200, Reconciled("INSERT", Id(70))}}}));
		REQUIRE_FALSE(flush.Next(batch, request));
		auto &c = flush.Changes();
		REQUIRE(c[0].status == Outcome::UNKNOWN);
		REQUIRE(c[0].error_message == "IRE answered INSERT of " + Id(70) + " for an update of " + Id(7) +
		                              ": possibly a duplicate CI; check it before running anything again");
		REQUIRE(c[1].status == Outcome::SKIPPED);
	}
	SECTION("a lost answer is not read back") {
		std::vector<Change> changes = {Staged(1, "PO-1")};
		Flush flush(changes, FlushLimits());
		std::vector<size_t> batch;
		std::string request;
		REQUIRE(flush.Next(batch, request));
		flush.Lost(batch, "connection lost during flush");
		REQUIRE(flush.Unsettled().empty());
		REQUIRE(flush.Changes()[0].error_message == "connection lost during flush; check by the coalesce or identifying fields before "
		                                            "running it again");
	}
}

TEST_CASE("import answers fail closed", "[flush][governed]") {
	auto run = [](const std::string &answer) {
		std::vector<Change> changes = {Staged(1, "PO-1"), Staged(2, "PO-2")};
		Flush flush(changes, FlushLimits());
		std::vector<size_t> batch;
		std::string request;
		REQUIRE(flush.Next(batch, request));
		flush.Answered(batch, Answer({{Parse(request)[0].id, {201, answer}}}));
		return flush;
	};
	const std::string head = R"({"import_set":"ISET1","staging_table":"u_imp_duckdb_incident","result":)";
	for (auto body : {head + "[{}]}", head + "[null]}", head + R"([{"transform_map":"m","status":"half-done","sys_id":"x"}]})"}) {
		INFO(body);
		auto flush = run(body);
		REQUIRE(flush.Changes()[0].status == Outcome::UNKNOWN);
		REQUIRE(flush.Changes()[1].status == Outcome::SKIPPED); // nothing more is sent after it
	}
	SECTION("one map inserted, another failed: partly applied, so unknown") {
		auto flush = run(head + R"([{"transform_map":"a","table":"incident","status":"inserted","sys_id":")" + Id(1) +
		                 R"("},{"transform_map":"b","table":"problem","status":"error","error_message":"boom"}]})");
		auto &c = flush.Changes()[0];
		REQUIRE(c.status == Outcome::UNKNOWN);
		REQUIRE(c.transform_status == "inserted,error");
		REQUIRE(c.error_message == "the transform maps applied it in part (the transform map b: boom); check by the coalesce field "
		                           "before running it again");
	}
	SECTION("inserted by one map, ignored by another: written, not ignored") {
		auto flush = run(head + R"([{"transform_map":"a","table":"incident","status":"inserted","sys_id":")" + Id(1) +
		                 R"("},{"transform_map":"b","table":"problem","status":"ignored"}]})");
		REQUIRE(flush.Changes()[0].status == Outcome::APPLIED);
		REQUIRE(flush.ErrorText(true).find("ignored") == std::string::npos);
	}
}

TEST_CASE("IRE: a long answer stays JSON; the data source is encoded", "[flush][governed]") {
	std::vector<Change> changes = {Ci("pc")};
	changes[0].data_source = "SAP & Co";
	Flush flush(changes, FlushLimits());
	std::vector<size_t> batch;
	std::string request;
	REQUIRE(flush.Next(batch, request));
	REQUIRE(Parse(request)[0].url == "/api/now/identifyreconcile?sysparm_data_source=SAP%20%26%20Co");
	const std::string big(6000, 'x');
	flush.Answered(batch, Answer({{Parse(request)[0].id, {200, R"({"result":{"items":[{"className":"cmdb_ci_computer","operation":"INSERT","sysId":")" +
	                                                                Id(5) + R"(","errorCount":0,"info":[")" + big + R"("]}]}})"}}}));
	auto &c = flush.Changes()[0];
	REQUIRE(c.status == Outcome::APPLIED);
	REQUIRE(c.ire_result == R"({"truncated":true,"className":"cmdb_ci_computer","operation":"INSERT","sysId":")" + Id(5) + R"("})");
}
