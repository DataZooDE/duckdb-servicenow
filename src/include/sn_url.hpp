#pragma once
// Pure: instance URL validation and REST URL building. No DuckDB headers.
#include <string>
#include <utility>
#include <vector>

namespace duckdb {
namespace servicenow {

struct InstanceUrl {
	std::string base; // scheme://host[:port], no trailing slash
	std::string host;
	int port = 443;
	bool secure = true;
};

//! Accepts https://host[:port][/], or a bare instance name (expands to <name>.service-now.com).
//! http:// only for loopback hosts and only with allow_insecure_loopback. Throws std::invalid_argument.
InstanceUrl ParseInstance(const std::string &input, bool allow_insecure_loopback);

//! " (got <input>)", or nothing when the input may contain credentials. For error texts.
std::string ShownInput(const std::string &input);

//! RFC 3986 percent-encoding; unreserved characters (A-Z a-z 0-9 - _ . ~) pass through.
std::string UrlEncode(const std::string &s);

//! k=v&k=v with both sides encoded, in the given order.
std::string QueryString(const std::vector<std::pair<std::string, std::string>> &params);

//! /api/now/table/<table>[/<sys_id>]; validates both. Throws std::invalid_argument.
std::string TablePath(const std::string &table, const std::string &sys_id = "");

bool IsValidTableName(const std::string &table);
bool IsValidSysId(const std::string &sys_id);

} // namespace servicenow
} // namespace duckdb
