#pragma once
// Table metadata from the instance (sys_db_object, sys_dictionary), cached per catalog.
#include "duckdb.hpp"
#include "sn_hierarchy.hpp"
#include "sn_http.hpp"
#include "sn_metadata.hpp"
#include "sn_paging.hpp"

#include <chrono>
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
	//! fails. `fresh` ignores what is cached; cached dictionary rows are used up to `max_age_s`.
	struct Loaded {
		TableSchema schema;
		std::chrono::steady_clock::time_point since; // when its oldest part was read
	};
	std::map<string, Loaded> Load(SnClient &client, const vector<string> &tables, int64_t max_age_s, bool fresh = false);

	//! Table names matching INCLUDE (all tables when empty), sorted.
	vector<string> List(SnClient &client, const vector<string> &include);

	//! Forget the table hierarchy; the next Load reads it again.
	void Clear();

	//! Counts Clear() calls: a table built from an older generation is out of date, in every catalog sharing this cache.
	uint64_t Generation();

private:
	struct Level { // one table's own dictionary rows, shared by everything that extends it
		vector<DictRow> rows;
		std::chrono::steady_clock::time_point loaded;
	};

	std::mutex lock;
	Hierarchy cached;
	std::chrono::steady_clock::time_point hierarchy_since; // its oldest row
	std::map<string, shared_ptr<const Level>> levels;
	uint64_t generation = 0; // Clear() while a Load runs: its result is not published
};

//! Throws the user-facing error for a page a scan cannot continue from.
void CheckStep(PageStep step, const string &table);

//! All rows of a table matching `query`, keyset-paged on sys_id, with a count so that the last page is known without
//! asking again. For narrow metadata tables. Values as raw strings.
vector<std::map<string, string>> FetchAll(SnClient &client, const string &table, const string &query,
                                          const string &fields);

} // namespace servicenow
} // namespace duckdb
