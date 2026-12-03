#pragma once
// servicenow_scan: the table function behind a catalog table (HLD sections 7 and 8).
#include "duckdb.hpp"
#include "sn_metadata.hpp"
#include "sn_secret.hpp"

namespace duckdb {
namespace servicenow {

unique_ptr<FunctionData> MakeScanBind(ClientContext &context, const Credentials &creds, const TableSchema &schema);
TableFunction ScanFunction();

} // namespace servicenow
} // namespace duckdb
