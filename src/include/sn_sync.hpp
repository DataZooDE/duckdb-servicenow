#pragma once
#include "duckdb.hpp"

namespace duckdb {
class ExtensionLoader;
namespace servicenow {
//! servicenow_sync(catalog, table, target := ...): the incremental mirror (docs/design/mirror-governed-writes.md).
void RegisterSync(ExtensionLoader &loader);
} // namespace servicenow
} // namespace duckdb
