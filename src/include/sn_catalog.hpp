#pragma once
#include "duckdb.hpp"
#include "sn_metadata.hpp"

namespace duckdb {
class ExtensionLoader;
namespace servicenow {

//! ATTACH '<instance>' AS sn (TYPE servicenow, SECRET ..., READ_ONLY, ALLOW_DELETE, INCLUDE, WRITE_ROUTES)
void RegisterCatalog(ExtensionLoader &loader);

struct Credentials;
//! The login an instance was attached with. Throws if `catalog` is not one.
Credentials CredentialsOf(ClientContext &context, const string &catalog);

//! The ServiceNow schema of a table of an attached catalog. Throws if `catalog` is not one.
TableSchema DescribeTable(ClientContext &context, const string &catalog, const string &table);

//! The same for another table of the catalog that `table` belongs to, to make a query faster: false if that does not work.
bool TryDescribeSibling(ClientContext &context, TableCatalogEntry &table, const string &name, TableSchema &out);

} // namespace servicenow
} // namespace duckdb
