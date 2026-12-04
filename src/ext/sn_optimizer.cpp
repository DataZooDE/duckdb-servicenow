#include "sn_functions.hpp"
#include "sn_scan.hpp"

#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"

namespace duckdb {
namespace servicenow {

namespace {

//! LIMIT n [OFFSET m] directly above a scan: the first page asks for n + m rows. Only a size, never a promise: DuckDB's own
//! LIMIT stays, and the scan goes on when the instance hides some of these rows. A filter in between means that more
//! rows are needed than the limit says.
void LimitHints(LogicalOperator &op) {
	if (op.type == LogicalOperatorType::LOGICAL_LIMIT) {
		auto &limit = op.Cast<LogicalLimit>();
		idx_t rows = 0;
		bool known = limit.limit_val.Type() == LimitNodeType::CONSTANT_VALUE;
		if (known) {
			rows = limit.limit_val.GetConstantValue();
		}
		if (limit.offset_val.Type() == LimitNodeType::CONSTANT_VALUE) {
			auto offset = limit.offset_val.GetConstantValue();
			known = known && rows + offset >= rows;
			rows += offset;
		} else if (limit.offset_val.Type() != LimitNodeType::UNSET) {
			known = false;
		}
		auto *child = op.children[0].get();
		while (child->type == LogicalOperatorType::LOGICAL_PROJECTION) {
			child = child->children[0].get();
		}
		if (known && rows > 0 && child->type == LogicalOperatorType::LOGICAL_GET) {
			auto &get = child->Cast<LogicalGet>();
			if (get.bind_data) {
				HintFirstPage(*get.bind_data, rows);
			}
		}
	}
	for (auto &child : op.children) {
		LimitHints(*child);
	}
}

} // namespace

void RegisterOptimizer(ExtensionLoader &loader) {
	OptimizerExtension extension;
	extension.optimize_function = [](OptimizerExtensionInput &, unique_ptr<LogicalOperator> &plan) {
		LimitHints(*plan);
	};
	OptimizerExtension::Register(DBConfig::GetConfig(loader.GetDatabaseInstance()), std::move(extension));
}

} // namespace servicenow
} // namespace duckdb
