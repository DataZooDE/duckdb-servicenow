#pragma once
// Reading bound expressions whose shape differs between DuckDB 1.5 and 2.0.
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_between_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb_compat.hpp"

namespace duckdb {
namespace servicenow {

namespace compat {
template <class E>
auto Children(const E &e, int) -> decltype((e.GetChildren())) {
	return e.GetChildren();
}
template <class E>
auto Children(const E &e, long) -> decltype((e.children)) {
	return e.children;
}
template <class E>
auto MutableChildren(E &e, int) -> decltype((e.GetChildrenMutable())) {
	return e.GetChildrenMutable();
}
template <class E>
auto MutableChildren(E &e, long) -> decltype((e.children)) {
	return e.children;
}
template <class E>
auto BindingOf(const E &e, int) -> decltype((e.Binding())) {
	return e.Binding();
}
template <class E>
auto BindingOf(const E &e, long) -> decltype((e.binding)) {
	return e.binding;
}
inline idx_t IndexOf(idx_t i) {
	return i;
}
template <class P>
auto IndexOf(const P &p) -> decltype(p.GetIndex()) {
	return p.GetIndex();
}
template <class F>
auto FunctionName(const F &f, int) -> decltype(duckdb_compat::Str(f.Function().GetName())) {
	return duckdb_compat::Str(f.Function().GetName());
}
template <class F>
auto FunctionName(const F &f, long) -> decltype(duckdb_compat::Str(f.function.name)) {
	return duckdb_compat::Str(f.function.name);
}
using Sides = std::pair<const Expression *, const Expression *>;
// 2.0: a comparison is a BoundFunctionExpression with static helpers on BoundComparisonExpression.
template <class C>
auto ComparisonSides(const Expression &e, int)
    -> decltype(C::Left(std::declval<const BoundFunctionExpression &>()), Sides()) {
	if (e.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return {nullptr, nullptr};
	}
	auto &f = e.Cast<BoundFunctionExpression>();
	return {&C::Left(f), &C::Right(f)};
}
// 1.5: a BoundComparisonExpression with left/right members.
template <class C>
auto ComparisonSides(const Expression &e, long) -> decltype(std::declval<const C &>().left, Sides()) {
	if (e.GetExpressionClass() != C::TYPE) {
		return {nullptr, nullptr};
	}
	auto &c = e.Cast<C>();
	return {c.left.get(), c.right.get()};
}
struct BetweenParts {
	const Expression *input = nullptr, *lower = nullptr, *upper = nullptr;
	bool lower_inclusive = false, upper_inclusive = false;
};
// 2.0: BETWEEN is a BoundFunctionExpression with static helpers.
template <class B>
auto Between(const Expression &e, int) -> decltype(B::Input(std::declval<const BoundFunctionExpression &>()), BetweenParts()) {
	if (e.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return {};
	}
	auto &f = e.Cast<BoundFunctionExpression>();
	return {&B::Input(f), &B::LowerBound(f), &B::UpperBound(f), B::LowerInclusive(f), B::UpperInclusive(f)};
}
// 1.5: a BoundBetweenExpression with members.
template <class B>
auto Between(const Expression &e, long) -> decltype(std::declval<const B &>().input, BetweenParts()) {
	if (e.GetExpressionClass() != B::TYPE) {
		return {};
	}
	auto &b = e.Cast<B>();
	return {b.input.get(), b.lower.get(), b.upper.get(), b.lower_inclusive, b.upper_inclusive};
}
//! An aggregate with nothing but its arguments: no DISTINCT, FILTER or ORDER BY.
template <class A>
auto IsPlain(const A &a, int) -> decltype(a.GetFilter(), bool()) {
	return !a.IsDistinct() && !a.GetFilter() && !a.GetOrderBys();
}
template <class A>
auto IsPlain(const A &a, long) -> decltype(a.filter, bool()) {
	return !a.IsDistinct() && !a.filter && !a.order_bys;
}
} // namespace compat

} // namespace servicenow
} // namespace duckdb
