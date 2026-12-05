#pragma once
// DuckDB values -> the text the Table API stores (sysparm_input_display_value=false: internal format, UTC).
// Pure: no DuckDB headers. Every function returns false with `error` set when the value cannot be stored as given.
#include <cstdint>
#include <string>
#include <vector>

namespace duckdb {
namespace servicenow {

//! `YYYY-MM-DD HH:MM:SS`; fractions of a second are cut off (ServiceNow keeps whole seconds). Years 1 ... 9999.
bool EncodeGlideDateTime(int64_t micros_utc, std::string &out, std::string &error);
//! `YYYY-MM-DD`.
bool EncodeGlideDate(int32_t days_since_epoch, std::string &out, std::string &error);
//! `HH:MM:SS`, fractions cut off.
bool EncodeGlideTime(int64_t micros_of_day, std::string &out, std::string &error);
//! A duration is stored as the date-time 1970-01-01 00:00:00 plus the duration. Months have no fixed length: refused, as are
//! negative durations.
bool EncodeGlideDuration(int32_t months, int32_t days, int64_t micros, std::string &out, std::string &error);
//! The shortest text that reads back as the same double. NaN and infinity are refused.
bool EncodeDouble(double value, std::string &out, std::string &error);
//! A list field: the elements joined by commas. An element that holds a comma would become two: refused.
bool EncodeList(const std::vector<std::string> &elements, std::string &out, std::string &error);

//! 32 lowercase hex digits: the form of every sys_id.
bool IsSysId(const std::string &s);
//! A new sys_id from 16 random bytes.
std::string SysIdFromBytes(const uint8_t (&bytes)[16]);

} // namespace servicenow
} // namespace duckdb
