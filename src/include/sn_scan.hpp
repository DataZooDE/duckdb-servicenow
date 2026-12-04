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

//! If this is a ServiceNow scan's bind data: no more than `rows` rows are expected to be read from it.
void HintFirstPage(FunctionData &bind_data, idx_t rows);

//! servicenow_conversion_failures()
void RegisterScanFunctions(ExtensionLoader &loader);

} // namespace servicenow
} // namespace duckdb
