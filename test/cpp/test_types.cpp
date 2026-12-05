#include <catch2/catch_test_macros.hpp>
#include "sn_types.hpp"

using namespace duckdb::servicenow;

TEST_CASE("internal types map to kinds (HLD section 6)", "[types]") {
	struct Case {
		const char *type;
		bool choices;
		SnKind kind;
	};
	const Case cases[] = {
	    {"GUID", false, SnKind::VARCHAR},          {"string", false, SnKind::VARCHAR},
	    {"journal_input", false, SnKind::VARCHAR}, {"sys_class_name", false, SnKind::VARCHAR},
	    {"integer", false, SnKind::INTEGER},       {"longint", false, SnKind::BIGINT},
	    {"decimal", false, SnKind::DOUBLE},        {"float", false, SnKind::DOUBLE},
	    {"currency", false, SnKind::CURRENCY},     {"price", false, SnKind::CURRENCY},
	    {"boolean", false, SnKind::BOOLEAN},       {"glide_date_time", false, SnKind::TIMESTAMP},
	    {"due_date", false, SnKind::TIMESTAMP},    {"glide_date", false, SnKind::DATE},
	    {"glide_time", false, SnKind::TIME},       {"glide_duration", false, SnKind::INTERVAL},
	    {"timer", false, SnKind::INTERVAL},        {"reference", false, SnKind::REFERENCE},
	    {"document_id", false, SnKind::REFERENCE}, {"glide_list", false, SnKind::LIST},
	    {"integer", true, SnKind::CHOICE},         {"string", true, SnKind::CHOICE},
	    {"reference", true, SnKind::REFERENCE},    {"glide_list", true, SnKind::LIST},
	    {"something_custom", false, SnKind::VARCHAR},
	};
	for (auto &c : cases) {
		INFO(c.type << " choices=" << c.choices);
		REQUIRE(KindOf(c.type, c.choices) == c.kind);
	}
}

TEST_CASE("glide_date_time decodes as UTC micros", "[types]") {
	int64_t us = 0;
	REQUIRE(ParseGlideDateTime("1970-01-01 00:00:00", us));
	REQUIRE(us == 0);
	REQUIRE(ParseGlideDateTime("2026-01-02 03:04:05", us));
	REQUIRE(us == 1767323045LL * 1000000LL);
	REQUIRE(ParseGlideDateTime("1969-12-31 23:59:59", us));
	REQUIRE(us == -1000000LL);
	REQUIRE_FALSE(ParseGlideDateTime("", us));
	REQUIRE_FALSE(ParseGlideDateTime("2026-13-01 00:00:00", us));
	REQUIRE_FALSE(ParseGlideDateTime("2026-01-02T03:04:05", us));
	REQUIRE_FALSE(ParseGlideDateTime("yesterday", us));
}

TEST_CASE("glide_date and glide_time", "[types]") {
	int32_t days = 0;
	REQUIRE(ParseGlideDate("1970-01-02", days));
	REQUIRE(days == 1);
	REQUIRE(ParseGlideDate("2000-03-01", days));
	REQUIRE(days == 11017);
	REQUIRE_FALSE(ParseGlideDate("2026-02-30", days));
	int64_t us = 0;
	REQUIRE(ParseGlideTime("01:02:03", us));
	REQUIRE(us == 3723LL * 1000000LL);
	REQUIRE(ParseGlideTime("1970-01-01 01:02:03", us)); // glide_time travels as a date-time on epoch
	REQUIRE(us == 3723LL * 1000000LL);
	REQUIRE_FALSE(ParseGlideTime("25:00:00", us));
}

TEST_CASE("durations are date-time offsets from the epoch (A-8)", "[types]") {
	int64_t s = 0;
	REQUIRE(ParseGlideDuration("1970-01-01 00:00:00", s));
	REQUIRE(s == 0);
	REQUIRE(ParseGlideDuration("1970-01-02 03:04:05", s));
	REQUIRE(s == 97445);
	REQUIRE(ParseGlideDuration("1970-02-01 00:00:00", s));
	REQUIRE(s == 31 * 86400);
	REQUIRE_FALSE(ParseGlideDuration("3 days", s));
}

TEST_CASE("booleans", "[types]") {
	bool b = false;
	REQUIRE(ParseBoolean("true", b));
	REQUIRE(b);
	REQUIRE(ParseBoolean("false", b));
	REQUIRE_FALSE(b);
	REQUIRE(ParseBoolean("1", b));
	REQUIRE(b);
	REQUIRE_FALSE(ParseBoolean("yes", b));
	REQUIRE_FALSE(ParseBoolean("", b));
}

TEST_CASE("currency: CODE;amount (A-7) and a bare amount", "[types]") {
	Currency c;
	REQUIRE(ParseCurrency("USD;1234.50", c));
	REQUIRE(c.code == "USD");
	REQUIRE(c.amount == "1234.50");
	REQUIRE(ParseCurrency("99.9", c));
	REQUIRE(c.code.empty());
	REQUIRE(c.amount == "99.9");
	REQUIRE(ParseCurrency("EUR;-3", c));
	REQUIRE(c.amount == "-3");
	REQUIRE_FALSE(ParseCurrency("USD;abc", c));
	REQUIRE_FALSE(ParseCurrency("", c));
}

TEST_CASE("glide_list splits on commas, empty is empty", "[types]") {
	REQUIRE(SplitGlideList("").empty());
	REQUIRE(SplitGlideList("a") == std::vector<std::string> {"a"});
	REQUIRE(SplitGlideList("a,b,,c") == std::vector<std::string> {"a", "b", "c"});
	REQUIRE(SplitGlideList(" a , b ") == std::vector<std::string> {"a", "b"});
}

TEST_CASE("durations of the Aggregate API", "[types]") {
	auto seconds = [](const std::string &s) {
		int64_t out = -1;
		return ParseStatsDuration(s, out) ? out : -1;
	};
	CHECK(seconds("00:00:43") == 43);
	CHECK(seconds("2063 05:58:43") == 2063LL * 86400 + 5 * 3600 + 58 * 60 + 43);
	CHECK(seconds("1 23:59:59") == 2 * 86400 - 1);
	for (auto bad : {"", "43", "x 00:00:01", "1  00:00:01", " 00:00:01", "-1 00:00:01", "00:60:00", "24:00:00", "99999999999999999999 00:00:00", "1970-01-01 00:00:01"}) {
		INFO(bad);
		CHECK(seconds(bad) == -1);
	}
}
