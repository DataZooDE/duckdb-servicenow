#pragma once
#include "duckdb.hpp"
#include "sn_metadata.hpp"

namespace duckdb {
class ExtensionLoader;
namespace servicenow {

//! ATTACH '<instance>' AS sn (TYPE servicenow, SECRET ..., READ_ONLY, ALLOW_DELETE, INCLUDE, WRITE_ROUTES)
void RegisterCatalog(ExtensionLoader &loader);

//! The ServiceNow schema of a table of an attached catalog. Throws if `catalog` is not one.
TableSchema DescribeTable(ClientContext &context, const string &catalog, const string &table);

} // namespace servicenow
} // namespace duckdb
