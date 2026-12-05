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

//! The parts that ^NQ joins with OR, as written. ^NQ inside a block about another table stays in its part.
std::vector<std::string> QueryGroups(const std::string &encoded);

//! Without ORDERBY, ORDERBYDESC and GROUPBY: they say how a list shows the records, not which.
std::string WithoutOrdering(const std::string &encoded);

//! Without empty terms, EQ and a leading NQ, which change nothing on an instance; a bare NQ is an error. The result can
//! have conditions appended: it never ends with a '^'. False and `error` if it cannot.
bool NormalizeQuery(const std::string &encoded, std::string &out, std::string &error);

//! `encoded` AND `conditions`: an encoded query has no brackets, so the conditions go into every group. `encoded` must be
//! normalized (NormalizeQuery).
std::string AndEachGroup(const std::string &encoded, const std::string &conditions);

} // namespace servicenow
} // namespace duckdb
