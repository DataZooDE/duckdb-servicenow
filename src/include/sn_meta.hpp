#pragma once
// Table metadata from the instance (sys_db_object, sys_dictionary, sys_choice), cached per catalog.
#include "duckdb.hpp"
#include "sn_http.hpp"
#include "sn_metadata.hpp"
#include "sn_paging.hpp"

#include <map>
#include <mutex>

namespace duckdb {
namespace servicenow {

LogicalType LogicalTypeOf(SnKind kind);

//! Safe for concurrent use: each Load works on its own copy of the hierarchy and publishes it at the end.
class MetadataCache {
public:
	//! Schemas for the named tables (lower case). A table the instance does not know is absent from the
	//! result; one whose ancestors the user may not read is an error. Nothing is cached when a request
	//! fails. `fresh` ignores what is cached.
	std::map<string, TableSchema> Load(SnClient &client, const vector<string> &tables, bool fresh = false);

	//! Table names matching INCLUDE (all tables when empty), sorted.
	vector<string> List(SnClient &client, const vector<string> &include);

	//! Forget the table hierarchy; the next Load reads it again.
	void Clear();

private:
	struct DbObject {
		string name;
		string super_sys_id;
	};
	struct Hierarchy {
		std::map<string, DbObject> by_sys_id;
		std::map<string, string> sys_id_by_name;

		void Add(vector<std::map<string, string>> &rows);
		//! Root first; empty for an unknown table. `missing` is the sys_id of an ancestor not loaded yet.
		vector<string> Chain(const string &table, string &missing) const;
	};

	std::mutex lock;
	Hierarchy cached;
	uint64_t generation = 0; // Clear() while a Load runs: its result is not published
};

//! Throws the user-facing error for a page a scan cannot continue from.
void CheckStep(PageStep step, const string &table);

//! All rows of a table matching `query`, keyset-paged on sys_id. Values as raw strings.
vector<std::map<string, string>> FetchAll(SnClient &client, const string &table, const string &query,
                                          const string &fields);

} // namespace servicenow
} // namespace duckdb
