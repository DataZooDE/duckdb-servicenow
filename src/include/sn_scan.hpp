#pragma once
// servicenow_scan: the table function behind a catalog table.
#include "duckdb.hpp"
#include "sn_metadata.hpp"
#include "sn_secret.hpp"

namespace duckdb {
class ExtensionLoader;
namespace servicenow {

//! Instances and proxies refuse URLs beyond about 8 KB. A filter or field list past its share (URL-encoded)
//! is not sent: DuckDB filters locally, or the instance returns all fields. The result is the same.
constexpr idx_t kMaxQueryBytes = 5000;

unique_ptr<FunctionData> MakeScanBind(ClientContext &context, const Credentials &creds, const TableSchema &schema,
                                      TableCatalogEntry &entry);
TableFunction ScanFunction();

//! If this is a ServiceNow scan's bind data: no more than `rows` rows are expected to be read from it.
void HintFirstPage(FunctionData &bind_data, idx_t rows);

//! If this is a ServiceNow scan's bind data: only the first `rows` rows in the order of schema column `column` (empty values
//! last) are needed. False if the scan cannot use that.
bool HintTopRows(FunctionData &bind_data, idx_t column, bool descending, idx_t rows);

//! The table behind a ServiceNow scan, if the instance applies all conditions the scan stands for exactly; `query` is
//! what it sends. Null for other functions.
struct ScanSource {
	const TableSchema *schema = nullptr;
	const Credentials *creds = nullptr;
	string catalog, query;
};
ScanSource ExactSource(const FunctionData &bind_data);

//! A reference, choice or list column of a ServiceNow scan: a STRUCT whose NULL-ness is that of its value member. Lists only
//! with `lists`: a filter on a list's value is not pushed to the instance.
bool StructColumnOf(const FunctionData &bind_data, idx_t column, bool lists = true);

//! A function whose identity lives in its bind data, which DuckDB does not serialize.
void ForbidSerialization(TableFunction &fn);

//! servicenow_conversion_failures()
void RegisterScanFunctions(ExtensionLoader &loader);

} // namespace servicenow
} // namespace duckdb
