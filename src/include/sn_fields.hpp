#pragma once
// Field names that a user wrote into a function argument, checked against the dictionary: an instance ignores a name it does
// not know, so a typo would silently change the result.
#include "duckdb.hpp"
#include "sn_metadata.hpp"

namespace duckdb {
namespace servicenow {

//! Messages start with `function` and name the argument.
class FieldResolver {
public:
	FieldResolver(ClientContext &context, string function, string catalog, TableSchema schema);

	//! The field behind `path` (caller_id.department.name). Its name is the path.
	ColumnSpec Resolve(const string &path, const string &argument);

	//! Checks every condition of an encoded query.
	void CheckQuery(const string &encoded, const string &argument);

private:
	ColumnSpec Walk(const string &path, const string &argument, bool in_query);
	const TableSchema &Table(const string &name);

	ClientContext &context;
	string function, catalog;
	TableSchema schema;
	std::map<string, TableSchema> others;
};

} // namespace servicenow
} // namespace duckdb
