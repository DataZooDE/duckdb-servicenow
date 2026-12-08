#include "sn_write.hpp"
#include "sn_aggregate.hpp"
#include "sn_expression.hpp"
#include "sn_functions.hpp"
#include "sn_meta.hpp"
#include "sn_scan.hpp"

#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/optimizer/column_binding_replacer.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"

#include <algorithm>

namespace duckdb {
namespace servicenow {

namespace {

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

//! LIMIT n [OFFSET m] directly above a scan: the first page asks for n + m rows. Only a size, never a promise: DuckDB's own
//! LIMIT stays, and the scan goes on when the instance hides some of these rows. A filter in between means that more
//! rows are needed than the limit says.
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

//! The column a group or an aggregate reads, if the instance treats it like DuckDB: integers, date-times, and booleans as groups.
bool StatsField(const Expression &e, LogicalOperator &child, const ScanSource &source, LogicalGet *&get, bool boolean, ColumnSpec &out) {
	idx_t column = 0;
	if (!ToScanColumn(e, child, get, column) || column >= source.schema->columns.size()) {
		return false;
	}
	out = source.schema->columns[column];
	return out.kind == SnKind::INTEGER || out.kind == SnKind::BIGINT || out.kind == SnKind::TIMESTAMP || (boolean && out.kind == SnKind::BOOLEAN);
}

//! Aggregate -> [projections that pass columns on] -> scan, with every condition applied exactly by the instance, becomes one
//! request to the Aggregate API. Only what it can represent completely (docs/design/aggregates-topn.md).
unique_ptr<LogicalOperator> ToStats(ClientContext &context, LogicalAggregate &agg) {
	if (agg.expressions.empty() || agg.grouping_sets.size() > 1 || !agg.grouping_functions.empty()) {
		return nullptr;
	}
	auto *op = agg.children[0].get();
	while (op->type == LogicalOperatorType::LOGICAL_PROJECTION) {
		op = op->children[0].get();
	}
	if (op->type != LogicalOperatorType::LOGICAL_GET || !op->Cast<LogicalGet>().bind_data) {
		return nullptr;
	}
	auto source = ExactSource(*op->Cast<LogicalGet>().bind_data);
	if (!source.schema) {
		return nullptr;
	}
	auto bind = make_uniq<StatsBind>();
	bind->creds = *source.creds;
	bind->base_url = ResolveInstance(context, *source.creds).base;
	bind->catalog = source.catalog;
	bind->table = source.schema->name;
	bind->query = source.query;
	bind->from_sql = true;
	LogicalGet *get = nullptr;
	vector<string> names;
	auto add = [&](StatsKind kind, ColumnSpec field, const LogicalType &type) {
		names.push_back((kind == StatsKind::GROUP ? "" : "aggregate_" + std::to_string(names.size()) + "_") + field.name);
		bind->columns.push_back({kind, std::move(field), type});
	};
	for (auto &group : agg.groups) {
		ColumnSpec field;
		if (!StatsField(*group, *agg.children[0], source, get, true, field) || std::find(names.begin(), names.end(), field.name) != names.end()) {
			return nullptr;
		}
		add(StatsKind::GROUP, field, LogicalTypeOf(field.kind));
	}
	for (auto &expression : agg.expressions) {
		if (expression->GetExpressionClass() != ExpressionClass::BOUND_AGGREGATE) {
			return nullptr;
		}
		auto &a = expression->Cast<BoundAggregateExpression>();
		auto name = compat::FunctionName(a, 0);
		auto &arguments = compat::Children(a, 0);
		if (!compat::IsPlain(a, 0)) {
			return nullptr;
		}
		if (name == "count_star" && arguments.empty() && duckdb_compat::ReturnType(a) == LogicalType::BIGINT) {
			add(StatsKind::COUNT, ColumnSpec(), LogicalType::BIGINT);
			continue;
		}
		ColumnSpec field;
		auto kind = name == "sum" ? StatsKind::SUM : name == "min" ? StatsKind::MIN : StatsKind::MAX;
		LogicalType type;
		string reason;
		if ((name != "sum" && name != "min" && name != "max") || arguments.size() != 1 ||
		    !StatsField(*arguments[0], *agg.children[0], source, get, false, field) || !StatsType(kind, field, type, reason) ||
		    type != duckdb_compat::ReturnType(a)) {
			return nullptr;
		}
		add(kind, field, type);
	}
	vector<LogicalType> types;
	decltype(LogicalGet::names) column_names;
	for (idx_t i = 0; i < names.size(); i++) {
		types.push_back(bind->columns[i].type);
		column_names.push_back(decltype(LogicalGet::names)::value_type(names[i]));
	}
	auto fn = StatsFunction();
	ForbidSerialization(fn);
	// the index of the groups, which come first: only the aggregates get new bindings
	auto stats = make_uniq<LogicalGet>(agg.group_index, decltype(LogicalGet::function)(fn), std::move(bind), types, column_names);
	for (idx_t i = 0; i < names.size(); i++) {
		stats->AddColumnId(i);
	}
	stats->ResolveOperatorTypes();
	return std::move(stats);
}

//! Replaces the aggregates below `node`; the new bindings are left to the caller, who knows the whole plan.
void AggregatesToStats(ClientContext &context, unique_ptr<LogicalOperator> &node, ColumnBindingReplacer &replacer) {
	for (auto &child : node->children) {
		AggregatesToStats(context, child, replacer);
	}
	if (node->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		return;
	}
	auto stats = ToStats(context, node->Cast<LogicalAggregate>());
	if (!stats) {
		return;
	}
	auto before = node->GetColumnBindings(), after = stats->GetColumnBindings();
	for (idx_t i = 0; i < before.size(); i++) {
		if (!(before[i] == after[i])) {
			replacer.replacement_bindings.emplace_back(before[i], after[i]);
		}
	}
	node = std::move(stats);
}

//! `x.value` for a reference, choice or list column `x` of a ServiceNow scan, else nothing.
unique_ptr<Expression> ValueOf(ClientContext &context, const Expression &e, LogicalOperator &op, bool lists) {
	for (auto &child : op.children) {
		// a WHERE between the count and the table passes the columns on unchanged
		auto *below = child.get();
		while (below->type == LogicalOperatorType::LOGICAL_FILTER && below->Cast<LogicalFilter>().projection_map.empty()) {
			below = below->children[0].get();
		}
		LogicalGet *get = nullptr;
		idx_t column = 0;
		if (!ToScanColumn(e, *below, get, column) || !StructColumnOf(*get->bind_data, column, lists)) {
			continue;
		}
		vector<unique_ptr<Expression>> args;
		args.push_back(e.Copy());
		args.push_back(make_uniq<BoundConstantExpression>(Value("value")));
		ErrorData error;
		auto extract = FunctionBinder(context).BindScalarFunction(duckdb_compat::Ident(DEFAULT_SCHEMA),
		                                                          duckdb_compat::Ident("struct_extract"), std::move(args), error);
		return extract;
	}
	return nullptr;
}

//! count(x), x IS NULL and x IS NOT NULL on a struct column ask only for x.value: the struct is NULL exactly when its wire value
//! is empty (sn_decode.cpp), so the answer is the same, and the scan needs no display values for it (twice the cost per cell on
//! the instance, and smaller pages). Rewritten before DuckDB prunes struct members, which then keeps only the value.
void ValueOnlyWhereEnough(ClientContext &context, LogicalOperator &op) {
	for (auto &child : op.children) {
		ValueOnlyWhereEnough(context, *child);
	}
	// in a WHERE, x.value IS NULL goes to the instance as xISEMPTY as x IS NULL does; a list's value is not pushed, so lists stay
	const bool filter = op.type == LogicalOperatorType::LOGICAL_FILTER;
	std::function<void(unique_ptr<Expression> &)> visit = [&](unique_ptr<Expression> &e) {
		if (e->GetExpressionClass() == ExpressionClass::BOUND_AGGREGATE) {
			auto &agg = e->Cast<BoundAggregateExpression>();
			auto &args = compat::MutableChildren(agg, 0);
			if (compat::FunctionName(agg, 0) == "count" && args.size() == 1 && compat::IsPlain(agg, 0)) {
				if (auto v = ValueOf(context, *args[0], op, true)) {
					args[0] = std::move(v);
				}
			}
		} else if (e->GetExpressionType() == ExpressionType::OPERATOR_IS_NULL ||
		           e->GetExpressionType() == ExpressionType::OPERATOR_IS_NOT_NULL) {
			auto &is = compat::MutableChildren(e->Cast<BoundOperatorExpression>(), 0);
			if (is.size() == 1) {
				if (auto v = ValueOf(context, *is[0], op, !filter)) {
					is[0] = std::move(v);
				}
			}
			return;
		}
		ExpressionIterator::EnumerateChildren(*e, [&](unique_ptr<Expression> &child) { visit(child); });
	};
	for (auto &e : op.expressions) {
		visit(e);
	}
}

} // namespace

void RegisterOptimizer(ExtensionLoader &loader) {
	OptimizerExtension extension;
	extension.pre_optimize_function = [](OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
		CheckWritePlan(*plan);
		ValueOnlyWhereEnough(input.context, *plan);
	};
	extension.optimize_function = [](OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
		Value on;
		if (duckdb_compat::TryGetContextSetting(input.context, "servicenow_aggregate_pushdown", on) && !on.IsNull() && BooleanValue::Get(on)) {
			ColumnBindingReplacer replacer;
			AggregatesToStats(input.context, plan, replacer);
			if (!replacer.replacement_bindings.empty()) {
				replacer.VisitOperator(*plan);
			}
		}
		Hints(*plan);
	};
	OptimizerExtension::Register(DBConfig::GetConfig(loader.GetDatabaseInstance()), std::move(extension));
}

} // namespace servicenow
} // namespace duckdb
