#pragma once
// Table metadata from the instance (sys_db_object, sys_dictionary, sys_choice), cached per catalog.
#include "duckdb.hpp"
#include "sn_http.hpp"
#include "sn_metadata.hpp"

#include <map>
#include <mutex>

namespace duckdb {
namespace servicenow {

LogicalType LogicalTypeOf(SnKind kind);

class MetadataCache {
public:
	//! Schemas for the named tables (lower case). A table the instance does not know is absent
	//! from the result. Nothing is cached when a request fails.
	std::map<string, TableSchema> Load(SnClient &client, const vector<string> &tables);

	//! Table names matching INCLUDE (all tables when empty), sorted.
	vector<string> List(SnClient &client, const vector<string> &include);

	//! Forget the table hierarchy; the next Load reads it again.
	void Clear();

private:
	struct DbObject {
		string name;
		string super_sys_id;
	};
	void FetchObjects(SnClient &client, const string &query);
	vector<string> Chain(const string &table);

	std::mutex lock;
	std::map<string, DbObject> by_sys_id;
	std::map<string, string> sys_id_by_name;
};

//! All rows of a table matching `query`, keyset-paged on sys_id. Values as raw strings.
vector<std::map<string, string>> FetchAll(SnClient &client, const string &table, const string &query,
                                          const string &fields);

} // namespace servicenow
} // namespace duckdb
