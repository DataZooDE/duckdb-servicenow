#pragma once

#include <string>

namespace duckdb {
namespace servicenow {

//! The extension's own CalVer version (vYYYY.MM.DD without the v), independent of DuckDB's.
//! Pure, so the Catch2 binary can assert on it without linking DuckDB.
std::string ServiceNowVersion();

//! The same string with static storage, for datazoo::BannerInfo.
const char *ServiceNowVersionCString();

} // namespace servicenow
} // namespace duckdb
