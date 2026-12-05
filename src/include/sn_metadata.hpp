#pragma once
// Pure: a table's columns from sys_dictionary rows along its inheritance chain.
#include "sn_types.hpp"

#include <string>
#include <utility>
#include <vector>

namespace duckdb {
namespace servicenow {

struct DictRow {
	std::string table;
	std::string element; // empty: the collection row describing the table itself
	std::string label;
	std::string internal_type;
	std::string reference;
	std::string choice; // 1 and 3: dropdown; 2: suggestions for a free-text field; 0 or empty: none
	int max_length = 0;
	bool read_only = false;
	bool mandatory = false;
	bool display = false;
	bool active = true;
};

struct ColumnSpec {
	std::string name;
	std::string label;
	std::string internal_type;
	std::string reference;
	std::string defined_on; // the ancestor whose dictionary introduces the field
	int max_length = 0;
	bool read_only = false;
	bool mandatory = false;
	bool display = false;
	bool has_choices = false; // a dropdown
	SnKind kind = SnKind::VARCHAR;
};

struct TableSchema {
	std::string name;
	std::vector<std::string> chain; // root first, the table last
	std::vector<ColumnSpec> columns;
	std::string display_column;
};

//! Same columns, types and flags: a reload found nothing new.
bool operator==(const ColumnSpec &a, const ColumnSpec &b);
bool operator==(const TableSchema &a, const TableSchema &b);

TableSchema BuildTableSchema(const std::string &table, const std::vector<std::string> &chain_root_first,
                             const std::vector<DictRow> &rows);

//! The field whose text is what a reference to a record of this table shows; "" when that is not certain.
std::string DisplayFilterField(const TableSchema &schema);

//! '*' and '?' globs, case-sensitive (table names are lower case).
bool MatchGlob(const std::string &pattern, const std::string &name);

//! An encoded query on sys_db_object.name for exact and trailing-'*' patterns; "" when any pattern
//! needs local matching (then all names are fetched and MatchGlob filters).
std::string IncludeQuery(const std::vector<std::string> &patterns);

} // namespace servicenow
} // namespace duckdb
