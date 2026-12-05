#pragma once
// Pure: what a hand-written encoded query refers to. An instance ignores a condition with a field or an operator it does not
// know, so a typo would silently return every record.
#include <string>
#include <vector>

namespace duckdb {
namespace servicenow {

struct QueryField {
	std::string path;    // as written, also dot-walked: caller_id.department; empty: the term does not start with a name
	std::string term;    // the whole condition
	bool readable = true; // false: no operator an instance knows follows the name
};

//! The fields of all conditions and orderings, in order. What is not a condition on this table (related-list queries, joins,
//! subqueries, text search) is left out: these are for the instance to judge. Anything else that cannot be read is reported.
std::vector<QueryField> QueryFields(const std::string &encoded);

} // namespace servicenow
} // namespace duckdb
