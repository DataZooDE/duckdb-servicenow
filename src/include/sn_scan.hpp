#pragma once
// servicenow_scan: the table function behind a catalog table (HLD sections 7 and 8).
#include "duckdb.hpp"
#include "sn_metadata.hpp"
#include "sn_secret.hpp"

namespace duckdb {
class ExtensionLoader;
namespace servicenow {

unique_ptr<FunctionData> MakeScanBind(ClientContext &context, const Credentials &creds, const TableSchema &schema,
                                      TableCatalogEntry &entry);
TableFunction ScanFunction();

//! servicenow_conversion_failures()
void RegisterScanFunctions(ExtensionLoader &loader);

} // namespace servicenow
} // namespace duckdb
