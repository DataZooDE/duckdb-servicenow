#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <stdexcept>
#include "sn_url.hpp"

using namespace duckdb::servicenow;

TEST_CASE("instance URL: https is normalised", "[url]") {
	auto u = ParseInstance("https://acme.service-now.com/", false);
	REQUIRE(u.base == "https://acme.service-now.com");
	REQUIRE(u.host == "acme.service-now.com");
	REQUIRE(u.port == 443);
	REQUIRE(u.secure);
	REQUIRE(ParseInstance("HTTPS://Acme.Service-Now.com", false).base == "https://acme.service-now.com");
	REQUIRE(ParseInstance("https://sn.example.com:8443", false).port == 8443);
}

TEST_CASE("instance URL: bare instance name expands", "[url]") {
	REQUIRE(ParseInstance("dev12345", false).base == "https://dev12345.service-now.com");
}

TEST_CASE("instance URL: plain http only on loopback with the opt-in", "[url]") {
	REQUIRE_THROWS_WITH(ParseInstance("http://acme.service-now.com", true),
	                    "servicenow: INSTANCE must use https:// (got http://acme.service-now.com)");
	REQUIRE_THROWS_WITH(ParseInstance("http://127.0.0.1:8099", false),
	                    "servicenow: http:// on loopback needs SET servicenow_allow_insecure_loopback = true");
	auto u = ParseInstance("http://127.0.0.1:8099", true);
	REQUIRE(u.base == "http://127.0.0.1:8099");
	REQUIRE(!u.secure);
	REQUIRE(u.port == 8099);
	REQUIRE(ParseInstance("http://localhost:1", true).host == "localhost");
}

TEST_CASE("instance URL: rejects paths, queries and junk", "[url]") {
	REQUIRE_THROWS_AS(ParseInstance("https://acme.service-now.com/api/now", false), std::invalid_argument);
	REQUIRE_THROWS_AS(ParseInstance("https://acme.service-now.com?x=1", false), std::invalid_argument);
	REQUIRE_THROWS_AS(ParseInstance("", false), std::invalid_argument);
	REQUIRE_THROWS_AS(ParseInstance("ftp://x", false), std::invalid_argument);
	REQUIRE_THROWS_AS(ParseInstance("https://user:pw@acme.service-now.com", false), std::invalid_argument);
	REQUIRE_THROWS_AS(ParseInstance("https://acme.service-now.com:99999", false), std::invalid_argument);
}

TEST_CASE("url encoding keeps unreserved characters and encodes the rest", "[url]") {
	REQUIRE(UrlEncode("abc-_.~09") == "abc-_.~09");
	REQUIRE(UrlEncode("a b^c=d&e,f@g") == "a%20b%5Ec%3Dd%26e%2Cf%40g");
	REQUIRE(UrlEncode("ä") == "%C3%A4");
}

TEST_CASE("query string preserves order", "[url]") {
	REQUIRE(QueryString({{"sysparm_query", "active=true^ORDERBYsys_id"}, {"sysparm_limit", "100"}}) ==
	        "sysparm_query=active%3Dtrue%5EORDERBYsys_id&sysparm_limit=100");
	REQUIRE(QueryString({}).empty());
}

TEST_CASE("table paths validate table and sys_id", "[url]") {
	REQUIRE(TablePath("incident") == "/api/now/table/incident");
	REQUIRE(TablePath("u_my_table", "0123456789abcdef0123456789abcdef") ==
	        "/api/now/table/u_my_table/0123456789abcdef0123456789abcdef");
	REQUIRE_THROWS_AS(TablePath("../sys_user"), std::invalid_argument);
	REQUIRE_THROWS_AS(TablePath("Incident"), std::invalid_argument);
	REQUIRE_THROWS_AS(TablePath("incident", "not-a-sys-id"), std::invalid_argument);
}

TEST_CASE("a rejected instance URL never shows credentials", "[url][security]") {
	for (auto &v : {"https://admin:hunter2@acme.service-now.com", "admin:hunter2@acme.service-now.com", "ftp://admin:hunter2@acme",
	                "https://acme.service-now.com?password=hunter2", "https://acme.service-now.com/#hunter2", "http://u:hunter2@acme",
	                "https://acme:hunter2@"}) {
		INFO(v);
		try {
			ParseInstance(v, true);
			FAIL("accepted");
		} catch (const std::invalid_argument &e) {
			CHECK(std::string(e.what()).find("hunter2") == std::string::npos);
			CHECK(std::string(e.what()).find("INSTANCE") != std::string::npos);
		}
	}
}

TEST_CASE("a host name without a scheme means https", "[url]") {
	CHECK(ParseInstance("acme.service-now.com", false).base == "https://acme.service-now.com");
	CHECK(ParseInstance("Acme.service-now.com/", false).base == "https://acme.service-now.com");
	CHECK(ParseInstance("servicenow.example.org:8443", false).base == "https://servicenow.example.org:8443");
}
