#pragma once
// Pure: predicates -> encoded query, exact-or-refuse (HLD section 7.2).
//
// Every translated predicate is one of
//   EXACT     the instance returns exactly the rows DuckDB would keep: the filter is claimed;
//   SUPERSET  the instance returns at least those rows (e.g. case-insensitive string =): the
//             encoded query narrows the transfer and DuckDB still applies the filter;
//   REFUSED   not sent at all.
#include "sn_metadata.hpp"

#include <functional>
#include <string>
#include <vector>

namespace duckdb {
namespace servicenow {

enum class PredOp {
	EQ,
	NE,
	LT,
	LE,
	GT,
	GE,
	IN,
	NOT_IN,
	IS_NULL,
	IS_NOT_NULL,
	STARTSWITH,
	ENDSWITH,
	CONTAINS,
	AND,
	OR
};

//! Which part of a reference/choice/list STRUCT a predicate reads; NONE for plain columns.
enum class Member { NONE, VALUE, DISPLAY, LINK };

struct Pred {
	PredOp op = PredOp::EQ;
	std::string column;
	Member member = Member::NONE;
	std::vector<std::string> values; // wire-format literals (UTC date-times, true/false, decimal numbers)
	std::vector<Pred> children;      // AND / OR
	bool partial = false;            // an AND whose untranslatable conjuncts were left out: never EXACT
};

enum class Pushed { REFUSED, SUPERSET, EXACT };

struct Translation {
	Pushed pushed = Pushed::REFUSED;
	std::string query; // empty when refused
	bool optional = false; // refers to another table's field, which the instance may refuse: the same query without it is right too
};

//! The field of a referenced table that a reference shows (DisplayFilterField); "" when it cannot be used.
using DisplayFieldOf = std::function<std::string(const std::string &table)>;

Translation Translate(const Pred &pred, const TableSchema &schema, const DisplayFieldOf &display_of = nullptr);

//! Joins translated conjuncts with '^'; refused ones are skipped.
std::string JoinConjuncts(const std::vector<Translation> &parts);

//! Whether `v` can stand as a value in an encoded query: no ^, @, line breaks, not NULL, no javascript: (A-11).
bool SafeQueryLiteral(const std::string &v);

} // namespace servicenow
} // namespace duckdb
