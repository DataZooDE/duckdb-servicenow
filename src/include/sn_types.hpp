#pragma once
// Pure: ServiceNow internal types -> column kinds, and wire-value decoders (HLD section 6).
#include <cstdint>
#include <string>
#include <vector>

namespace duckdb {
namespace servicenow {

enum class SnKind {
	VARCHAR,
	BOOLEAN,
	INTEGER,
	BIGINT,
	DOUBLE,
	CURRENCY,  // STRUCT(amount DECIMAL(20,4), currency VARCHAR)
	TIMESTAMP, // TIMESTAMPTZ, UTC on the wire
	DATE,
	TIME,
	INTERVAL,
	REFERENCE, // STRUCT(value, display, link)
	CHOICE,    // STRUCT(value, display, link), link NULL
	LIST       // STRUCT(value VARCHAR[], display VARCHAR[], link VARCHAR[])
};

//! Unknown types map to VARCHAR: a scan never fails on a type it does not know.
SnKind KindOf(const std::string &internal_type, bool has_choices);

bool ParseGlideDateTime(const std::string &s, int64_t &micros_utc);
bool ParseGlideDate(const std::string &s, int32_t &days_since_epoch);
bool ParseGlideTime(const std::string &s, int64_t &micros_of_day);
bool ParseGlideDuration(const std::string &s, int64_t &seconds);
//! The Aggregate API writes durations as "[days ]HH:MM:SS".
bool ParseStatsDuration(const std::string &s, int64_t &seconds);
bool ParseBoolean(const std::string &s, bool &out);

struct Currency {
	std::string code;   // empty when the wire value has no CODE; prefix
	std::string amount; // decimal text, validated
};
bool ParseCurrency(const std::string &s, Currency &out);

std::vector<std::string> SplitGlideList(const std::string &s);

} // namespace servicenow
} // namespace duckdb
