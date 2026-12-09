#pragma once
#include "duckdb.hpp"

namespace duckdb {
class ExtensionLoader;
namespace servicenow {
//! servicenow_history(catalog, table, ...): field changes from sys_audit, for the records and fields the user may read.
void RegisterHistory(ExtensionLoader &loader);
} // namespace servicenow
} // namespace duckdb
