#pragma once
// Pure: the inheritance of tables, from sys_db_object rows.
#include <map>
#include <string>
#include <vector>

namespace duckdb {
namespace servicenow {

struct Hierarchy {
	struct Table {
		std::string name;
		std::string parent; // sys_id; empty for a root
	};
	std::map<std::string, Table> by_sys_id;
	std::map<std::string, std::string> sys_id_by_name;

	//! sysparm_fields for a table and `levels` named ancestors in one request, by dot-walking super_class. Ends with
	//! the id of one more parent, so that a deeper chain is noticed.
	static std::string Fields(int levels);

	//! Takes in a row with any number of the fields above (and sys_id). A parent whose id came without a name
	//! is hidden from the user: it stays unknown, so Chain reports it as missing.
	void Add(const std::map<std::string, std::string> &row);

	//! Root first; empty for an unknown table. `missing` is the sys_id of an ancestor that is not known.
	std::vector<std::string> Chain(const std::string &table, std::string &missing) const;
};

} // namespace servicenow
} // namespace duckdb
