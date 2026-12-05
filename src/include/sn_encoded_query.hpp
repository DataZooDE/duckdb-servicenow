#pragma once
// Pure: what a hand-written encoded query refers to. An instance ignores a condition on a field it does not know, so a
// typo would silently return every row.
#include <string>
#include <vector>

namespace duckdb {
namespace servicenow {

struct QueryField {
	std::string path;         // as written, also dot-walked: caller_id.department
	bool is_condition = true; // false: the term has no operator, which an instance ignores
};

//! The fields of all conditions and orderings, in order. What is not a condition on a field (RLQUERY, JOIN, SUBQUERY, text
//! search) is left out: these are for the instance to judge.
std::vector<QueryField> QueryFields(const std::string &encoded);

} // namespace servicenow
} // namespace duckdb
