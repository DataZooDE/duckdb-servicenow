#pragma once
// Wire cells -> DuckDB values (HLD section 6).
#include "duckdb.hpp"
#include "sn_metadata.hpp"

namespace duckdb_yyjson {
struct yyjson_val;
} // namespace duckdb_yyjson

namespace duckdb {
namespace servicenow {

//! A JSON scalar as text; "" for null, arrays and objects.
string Text(duckdb_yyjson::yyjson_val *v);

bool ParseInt(const string &s, int64_t &out);
bool ParseDouble(const string &s, double &out);

Value ListOf(const std::vector<std::string> &items);

//! One wire cell -> a DuckDB value; NULL for empty, NULL and `failed` for what does not parse.
Value Decode(const ColumnSpec &c, const string &raw, const string *display, const string &base_url, bool &failed);

} // namespace servicenow
} // namespace duckdb
