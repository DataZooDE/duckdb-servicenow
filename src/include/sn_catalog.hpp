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

//! What the ATTACH allows: READ_ONLY false, ALLOW_DELETE true. Throws if `catalog` is not a ServiceNow catalog.
struct AttachAccess {
	bool writable = false;
	bool allow_delete = false;
};
AttachAccess AccessOf(ClientContext &context, const string &catalog);

//! The catalog entry of a table of an attached catalog, loaded. Throws if there is none.
TableCatalogEntry &CatalogTable(ClientContext &context, const string &catalog, const string &table);

//! The text field that a reference to table `name` of the same catalog shows; "" if that is not certain. Never fails.
string ShownField(ClientContext &context, TableCatalogEntry &table, const string &name);

} // namespace servicenow
} // namespace duckdb
