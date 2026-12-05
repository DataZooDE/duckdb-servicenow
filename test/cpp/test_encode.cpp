#include <catch2/catch_test_macros.hpp>
#include "sn_encode.hpp"
#include "sn_types.hpp"

#include <cmath>
#include <cstring>
#include <limits>
#include <random>

using namespace duckdb::servicenow;

namespace {
std::string Ok(bool ok, const std::string &out, const std::string &error) {
	INFO(error);
	REQUIRE(ok);
	REQUIRE(error.empty());
	return out;
}
} // namespace

TEST_CASE("date-times are written in UTC, whole seconds", "[encode]") {
	std::string out, error;
	REQUIRE(Ok(EncodeGlideDateTime(0, out, error), out, error) == "1970-01-01 00:00:00");
	// 2026-12-05 13:04:05.999999 UTC: the fraction is cut off, never rounded up into the next second
	REQUIRE(Ok(EncodeGlideDateTime(1796475845999999LL, out, error), out, error) == "2026-12-05 13:04:05");
	// before 1970 the fraction still goes towards the earlier second
	REQUIRE(Ok(EncodeGlideDateTime(-1, out, error), out, error) == "1969-12-31 23:59:59");
	REQUIRE(Ok(EncodeGlideDateTime(-62135596800000000LL, out, error), out, error) == "0001-01-01 00:00:00");
	REQUIRE(Ok(EncodeGlideDateTime(253402300799000000LL, out, error), out, error) == "9999-12-31 23:59:59");
	REQUIRE_FALSE(EncodeGlideDateTime(253402300800000000LL, out, error));
	REQUIRE(error == "10000-01-01 00:00:00 is outside the years 1 to 9999 that ServiceNow stores");
	REQUIRE_FALSE(EncodeGlideDateTime(std::numeric_limits<int64_t>::min(), out, error));
}

TEST_CASE("every written date-time reads back as itself", "[encode]") {
	std::mt19937_64 rng(42);
	std::uniform_int_distribution<int64_t> seconds(-62135596800LL, 253402300799LL);
	for (int i = 0; i < 20000; i++) {
		const int64_t s = seconds(rng);
		std::string out, error;
		REQUIRE(EncodeGlideDateTime(s * 1000000 + 123456, out, error));
		int64_t back;
		REQUIRE(ParseGlideDateTime(out, back));
		REQUIRE(back == s * 1000000);
	}
}

TEST_CASE("dates and times", "[encode]") {
	std::string out, error;
	REQUIRE(Ok(EncodeGlideDate(0, out, error), out, error) == "1970-01-01");
	REQUIRE(Ok(EncodeGlideDate(20792, out, error), out, error) == "2026-12-05");
	REQUIRE(Ok(EncodeGlideDate(-719162, out, error), out, error) == "0001-01-01");
	REQUIRE(Ok(EncodeGlideDate(11016, out, error), out, error) == "2000-02-29");
	REQUIRE_FALSE(EncodeGlideDate(-719163, out, error));
	REQUIRE(Ok(EncodeGlideTime(0, out, error), out, error) == "00:00:00");
	REQUIRE(Ok(EncodeGlideTime(86399999999LL, out, error), out, error) == "23:59:59");
	REQUIRE(Ok(EncodeGlideTime(3723500000LL, out, error), out, error) == "01:02:03");
	for (int32_t d = -800000; d < 3000000; d += 997) {
		REQUIRE(EncodeGlideDate(d, out, error) == (d >= -719162 && d <= 2932896));
		if (!error.empty()) {
			error.clear();
			continue;
		}
		int32_t back;
		REQUIRE(ParseGlideDate(out, back));
		REQUIRE(back == d);
	}
}

TEST_CASE("durations count from the epoch", "[encode]") {
	std::string out, error;
	REQUIRE(Ok(EncodeGlideDuration(0, 0, 0, out, error), out, error) == "1970-01-01 00:00:00");
	REQUIRE(Ok(EncodeGlideDuration(0, 2, 4LL * 3600 * 1000000, out, error), out, error) == "1970-01-03 04:00:00");
	REQUIRE(Ok(EncodeGlideDuration(0, 40, 0, out, error), out, error) == "1970-02-10 00:00:00");
	REQUIRE(Ok(EncodeGlideDuration(0, 0, 90061500000LL, out, error), out, error) == "1970-01-02 01:01:01");
	int64_t back;
	REQUIRE(EncodeGlideDuration(0, 3, 7200000000LL, out, error));
	REQUIRE(ParseGlideDuration(out, back));
	REQUIRE(back == 3 * 86400 + 7200);
	REQUIRE_FALSE(EncodeGlideDuration(1, 0, 0, out, error));
	REQUIRE(error == "an interval with months has no fixed length: give it in days, for example INTERVAL 30 DAY");
	REQUIRE_FALSE(EncodeGlideDuration(0, -1, 0, out, error));
	REQUIRE(error == "a negative interval is not a duration ServiceNow stores");
	REQUIRE_FALSE(EncodeGlideDuration(0, 1, -86400000001LL, out, error));
	// far beyond the year 9999, and beyond what int64 microseconds hold: an error, never a wrapped value
	REQUIRE_FALSE(EncodeGlideDuration(0, 213503983, 0, out, error));
	REQUIRE_FALSE(EncodeGlideDuration(0, 2147483647, 9223372036854775807LL, out, error));
	REQUIRE(Ok(EncodeGlideDuration(0, 2932896, 86399999999LL, out, error), out, error) == "9999-12-31 23:59:59");
	REQUIRE_FALSE(EncodeGlideDuration(0, 2932897, 0, out, error));
}

TEST_CASE("doubles in their shortest exact form", "[encode]") {
	std::string out, error;
	REQUIRE(Ok(EncodeDouble(0.1, out, error), out, error) == "0.1");
	REQUIRE(Ok(EncodeDouble(2.5, out, error), out, error) == "2.5");
	REQUIRE(Ok(EncodeDouble(-3, out, error), out, error) == "-3");
	REQUIRE(Ok(EncodeDouble(1e21, out, error), out, error) == "1000000000000000000000");
	REQUIRE(Ok(EncodeDouble(1.5e-7, out, error), out, error) == "0.00000015");
	REQUIRE(Ok(EncodeDouble(-0.0, out, error), out, error) == "0");
	REQUIRE(Ok(EncodeDouble(123456.789, out, error), out, error) == "123456.789");
	REQUIRE(Ok(EncodeDouble(0.30000000000000004, out, error), out, error) == "0.30000000000000004");
	REQUIRE_FALSE(EncodeDouble(std::nan(""), out, error));
	REQUIRE(error == "NaN is not a number ServiceNow stores");
	REQUIRE_FALSE(EncodeDouble(std::numeric_limits<double>::infinity(), out, error));
	std::mt19937_64 rng(7);
	for (int i = 0; i < 20000; i++) {
		uint64_t bits = rng();
		double d;
		static_assert(sizeof(d) == sizeof(bits), "");
		std::memcpy(&d, &bits, sizeof(d));
		if (!std::isfinite(d)) {
			continue;
		}
		REQUIRE(EncodeDouble(d, out, error));
		REQUIRE(out.find_first_of("eE") == std::string::npos);
		REQUIRE(std::strtod(out.c_str(), nullptr) == d);
	}
}

TEST_CASE("lists", "[encode]") {
	std::string out, error;
	REQUIRE(Ok(EncodeList({}, out, error), out, error).empty());
	REQUIRE(Ok(EncodeList({"a1", "b2"}, out, error), out, error) == "a1,b2");
	REQUIRE_FALSE(EncodeList({"a,b"}, out, error));
	REQUIRE(error == "the list element 'a,b' holds a comma: ServiceNow would read it as two elements");
}

TEST_CASE("sys_ids", "[encode]") {
	REQUIRE(IsSysId("0123456789abcdef0123456789abcdef"));
	REQUIRE_FALSE(IsSysId("0123456789ABCDEF0123456789abcdef"));
	REQUIRE_FALSE(IsSysId("0123456789abcdef0123456789abcde"));
	REQUIRE_FALSE(IsSysId("0123456789abcdef0123456789abcdeg"));
	REQUIRE_FALSE(IsSysId(""));
	const uint8_t bytes[16] = {0, 1, 0x7f, 0x80, 0xff, 0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80, 0x90, 0xa0, 0xb0};
	auto id = SysIdFromBytes(bytes);
	REQUIRE(id == "00017f80ff102030405060708090a0b0");
	REQUIRE(IsSysId(id));
}
