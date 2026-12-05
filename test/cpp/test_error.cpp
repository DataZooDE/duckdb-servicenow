#include <catch2/catch_test_macros.hpp>
#include "sn_error.hpp"

using namespace duckdb::servicenow;

TEST_CASE("Table API failure envelope", "[error]") {
	auto e = ParseError(401, R"({"error":{"message":"User is not authenticated","detail":"Required to provide Auth information"},"status":"failure"})");
	REQUIRE(e.http_status == 401);
	REQUIRE(e.message == "User is not authenticated");
	REQUIRE(e.detail == "Required to provide Auth information");
	REQUIRE(e.kind == ErrorKind::AUTH);
	REQUIRE(FormatError(e, "GET", "/api/now/table/incident") ==
	        "ServiceNow 401 on GET /api/now/table/incident: User is not authenticated "
	        "(Required to provide Auth information)");
}

TEST_CASE("null and missing detail", "[error]") {
	auto e = ParseError(400, R"({"error":{"message":"Invalid table nope","detail":null},"status":"failure"})");
	REQUIRE(e.message == "Invalid table nope");
	REQUIRE(e.detail.empty());
	REQUIRE(e.kind == ErrorKind::BAD_REQUEST);
	REQUIRE(FormatError(e, "GET", "/x") == "ServiceNow 400 on GET /x: Invalid table nope");
}

TEST_CASE("OAuth error shape", "[error]") {
	auto e = ParseError(401, R"({"error":"access_denied","error_description":"Client authentication failed"})");
	REQUIRE(e.message == "access_denied");
	REQUIRE(e.detail == "Client authentication failed");
}

TEST_CASE("status classes", "[error]") {
	REQUIRE(ParseError(403, R"({"error":{"message":"Operation Failed","detail":"x"},"status":"failure"})").kind ==
	        ErrorKind::REJECTED);
	REQUIRE(ParseError(404, "{}").kind == ErrorKind::NOT_FOUND);
	REQUIRE(ParseError(429, "{}").kind == ErrorKind::RATE_LIMITED);
	REQUIRE(ParseError(503, "").kind == ErrorKind::TRANSIENT);
	REQUIRE(ParseError(500, "").kind == ErrorKind::SERVER);
	REQUIRE(IsRetryable(ErrorKind::RATE_LIMITED));
	REQUIRE(IsRetryable(ErrorKind::TRANSIENT));
	REQUIRE(!IsRetryable(ErrorKind::REJECTED));
}

TEST_CASE("non-JSON bodies: hibernating PDI and HTML login page", "[error]") {
	auto h = ParseError(200, "<html><title>Instance Hibernating page</title>...</html>");
	REQUIRE(h.kind == ErrorKind::HIBERNATING);
	REQUIRE(h.message == "instance is hibernating; wake it at developer.servicenow.com");
	auto l = ParseError(200, "<html><body>login.do</body></html>");
	REQUIRE(l.kind == ErrorKind::NOT_JSON);
	REQUIRE(l.message == "expected JSON, got HTML (login page or proxy?)");
	auto empty = ParseError(502, "");
	REQUIRE(empty.message == "HTTP 502 with empty body");
}

TEST_CASE("long bodies are truncated in messages", "[error]") {
	auto e = ParseError(500, std::string(1000, 'x'));
	REQUIRE(e.message.size() <= 220);
}

TEST_CASE("retry delay honours Retry-After, else exponential backoff with a cap", "[error]") {
	REQUIRE(RetryDelayMs("0", 0) == 0);
	REQUIRE(RetryDelayMs("2", 5) == 2000);
	REQUIRE(RetryDelayMs("", 0) == 500);
	REQUIRE(RetryDelayMs("", 1) == 1000);
	REQUIRE(RetryDelayMs("", 3) == 4000);
	REQUIRE(RetryDelayMs("", 20) == 30000);
	REQUIRE(RetryDelayMs("junk", 0) == 500);
	REQUIRE(RetryDelayMs("100000", 0) == 60000);
}

TEST_CASE("secrets are cut out of server text", "[error][security]") {
	CHECK(RedactSecrets("a hunter2 b hunter2", {"hunter2"}) == "a *** b ***");
	CHECK(RedactSecrets("token hunter2hunter2x", {"hunter2", "hunter2x"}) == "token ******");
	CHECK(RedactSecrets("abc", {"", "abc"}) == "abc");
	CHECK(RedactSecrets("*** stays", {"****"}) == "*** stays");
}

TEST_CASE("a secret as it appears inside a JSON string", "[error]") {
	// servicenow_request returns bodies as they came: an instance that echoes a password escapes it
	CHECK(JsonEscaped("plain") == "plain");
	CHECK(JsonEscaped("pa\"ss\\word") == "pa\\\"ss\\\\word");
	CHECK(JsonEscaped("a\nb\tc") == "a\\nb\\tc");
	CHECK(JsonEscaped(std::string("x\x01y", 3)) == "x\\u0001y");
	CHECK(RedactSecrets("{\"echo\": \"pa\\\"ss\\\\word\"}", {JsonEscaped("pa\"ss\\word")}) == "{\"echo\": \"***\"}");
}
