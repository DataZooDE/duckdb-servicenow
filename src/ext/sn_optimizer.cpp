#include "sn_functions.hpp"
#include "sn_scan.hpp"

#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "sn_expression.hpp"

namespace duckdb {
namespace servicenow {

namespace {

//! LIMIT n [OFFSET m] directly above a scan: the first page asks for n + m rows. Only a size, never a promise: DuckDB's own
//! LIMIT stays, and the scan goes on when the instance hides some of these rows. A filter in between means that more
//! rows are needed than the limit says.
bool ToScanColumn(const Expression &e, LogicalOperator &child, LogicalGet *&get, idx_t &column);

//! ORDER BY c [DESC] [, ...] LIMIT n [OFFSET m] directly above a scan: it can do with the rows up to a bound on c. DuckDB's own
//! operator stays. Any filter in between means that the rows the bound is made of might not count.
void TopHint(LogicalTopN &top) {
	if (top.orders.empty() || top.limit == 0 || top.limit + top.offset < top.limit ||
	    top.orders[0].null_order != OrderByNullType::NULLS_LAST) {
		return;
	}
	LogicalGet *get = nullptr;
	idx_t column = 0;
	if (ToScanColumn(*top.orders[0].expression, *top.children[0], get, column)) {
		HintTopRows(*get->bind_data, column, top.orders[0].type == OrderType::DESCENDING, top.limit + top.offset);
	}
}

void Hints(LogicalOperator &op) {
	if (op.type == LogicalOperatorType::LOGICAL_TOP_N) {
		TopHint(op.Cast<LogicalTopN>());
	}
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
		Hints(*child);
	}
}

//! The table column behind a column reference, through projections that only pass it on.
bool ToScanColumn(const Expression &e, LogicalOperator &child, LogicalGet *&get, idx_t &column) {
	auto *expression = &e;
	auto *op = &child;
	while (true) {
		if (expression->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			return false;
		}
		auto binding = compat::BindingOf(expression->Cast<BoundColumnRefExpression>(), 0);
		auto index = compat::IndexOf(binding.column_index);
		if (op->type == LogicalOperatorType::LOGICAL_PROJECTION) {
			auto &projection = op->Cast<LogicalProjection>();
			if (!(binding.table_index == projection.table_index) || index >= projection.expressions.size()) {
				return false;
			}
			expression = projection.expressions[index].get();
			op = op->children[0].get();
			continue;
		}
		if (op->type != LogicalOperatorType::LOGICAL_GET) {
			return false;
		}
		get = &op->Cast<LogicalGet>();
		auto &ids = get->GetColumnIds();
		if (!(binding.table_index == get->table_index) || index >= ids.size() || ids[index].HasChildren() || !get->bind_data) {
			return false;
		}
		column = ids[index].GetPrimaryIndex();
		return true;
	}
}

} // namespace

void RegisterOptimizer(ExtensionLoader &loader) {
	OptimizerExtension extension;
	extension.optimize_function = [](OptimizerExtensionInput &, unique_ptr<LogicalOperator> &plan) {
		Hints(*plan);
	};
	OptimizerExtension::Register(DBConfig::GetConfig(loader.GetDatabaseInstance()), std::move(extension));
}

} // namespace servicenow
} // namespace duckdb
