#include <catch2/catch_test_macros.hpp>
#include <regex>
#include "sn_version.hpp"

TEST_CASE("version is CalVer YYYY.MM.DD", "[version]") {
	const std::string v = duckdb::servicenow::ServiceNowVersion();
	REQUIRE(std::regex_match(v, std::regex(R"(\d{4}\.\d{2}\.\d{2})")));
	REQUIRE(std::string(duckdb::servicenow::ServiceNowVersionCString()) == v);
}
