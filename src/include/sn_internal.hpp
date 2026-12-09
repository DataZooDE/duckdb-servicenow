// Internal SQL for functions built from other functions (servicenow_sync, servicenow_history): a connection of its own that
// sees the caller's servicenow settings and is interrupted with the caller, and the id checks they share.
#pragma once

#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb_compat.hpp"
#include "sn_encode.hpp"

#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <set>
#include <thread>

namespace duckdb {
namespace servicenow {

inline string Quote(const string &identifier) {
	return "\"" + StringUtil::Replace(identifier, "\"", "\"\"") + "\"";
}

inline string Literal(const string &text) {
	return "'" + StringUtil::Replace(text, "'", "''") + "'";
}

//! The settings of the caller that a run must see on its internal connection.
inline const char *const kCopied[] = {"servicenow_allow_insecure_loopback", "servicenow_max_retries", "servicenow_ca_cert_file",
                               "servicenow_page_size", "servicenow_max_streams", "servicenow_partition_threshold",
                               "servicenow_metadata_ttl", "servicenow_pushdown", "TimeZone"};

//! Runs SQL on the internal connection; the caller's Ctrl-C interrupts it.
class Internal {
public:
	explicit Internal(ClientContext &caller_p) : caller(caller_p), con(*caller_p.db) {
		for (auto name : kCopied) {
			Value v;
			if (duckdb_compat::TryGetContextSetting(caller, name, v) && !v.IsNull()) {
				Run("SET " + string(name) + " = " + v.ToSQLString());
			}
		}
	}
	using Rows = std::vector<std::vector<Value>>;
	//! Whether db.schema.table exists, looked up in that catalog only: duckdb_tables() would list every attached catalog's
	//! tables, a ServiceNow catalog's names included (one more request on DuckDB 1.5).
	bool TableExists(const string &db, const string &schema, const string &table) {
		bool found = false;
		con.context->RunFunctionInTransaction([&]() {
			auto catalog = Catalog::GetCatalogEntry(*con.context, duckdb_compat::Ident(db));
			found = catalog && duckdb_compat::GetEntry<TableCatalogEntry>(*catalog, *con.context, schema, table) != nullptr;
		});
		return found;
	}
	//! The columns (name, type) of db.schema.table, from that catalog only (see TableExists).
	std::map<string, string> TableColumns(const string &db, const string &schema, const string &table) {
		std::map<string, string> out;
		con.context->RunFunctionInTransaction([&]() {
			auto catalog = Catalog::GetCatalogEntry(*con.context, duckdb_compat::Ident(db));
			auto entry = catalog ? duckdb_compat::GetEntry<TableCatalogEntry>(*catalog, *con.context, schema, table) : nullptr;
			if (entry) {
				for (auto &col : entry->GetColumns().Logical()) {
					out[duckdb_compat::Str(col.GetName())] = col.Type().ToString();
				}
			}
		});
		return out;
	}
	//! `forward_interrupt` false: cleanup after a failure, which must run although the caller was cancelled.
	Rows Run(const string &sql, bool forward_interrupt = true) {
		if (!forward_interrupt) {
			auto result = con.Query(sql);
			if (result->HasError()) {
				result->ThrowError();
			}
			return duckdb_compat::FetchRows(*result);
		}
		std::atomic<bool> finished {false};
		std::mutex m;
		std::condition_variable cv;
		std::thread watcher([&] {
			std::unique_lock<std::mutex> lock(m);
			while (!finished) {
				if (caller.IsInterrupted()) {
					con.Interrupt();
				}
				cv.wait_for(lock, std::chrono::milliseconds(100));
			}
		});
		unique_ptr<QueryResult> result;
		try {
			result = con.Query(sql);
		} catch (...) {
			Stop(finished, m, cv, watcher);
			throw;
		}
		Stop(finished, m, cv, watcher);
		if (result->HasError()) {
			result->ThrowError();
		}
		return duckdb_compat::FetchRows(*result);
	}
	Value One(const string &sql) {
		auto r = Run(sql);
		return r.empty() || r[0].empty() ? Value() : r[0][0];
	}

private:
	static void Stop(std::atomic<bool> &finished, std::mutex &m, std::condition_variable &cv, std::thread &watcher) {
		{
			std::lock_guard<std::mutex> lock(m);
			finished = true;
		}
		cv.notify_all();
		watcher.join();
	}
	ClientContext &caller;
	Connection con;
};

//! 'a', 'b', ... as an SQL list, only of well-formed sys_ids.
inline string InList(const vector<string> &ids) {
	string in;
	for (auto &id : ids) {
		if (IsSysId(id)) {
			in += (in.empty() ? "" : ", ") + Literal(id);
		}
	}
	return in.empty() ? "NULL" : in;
}

//! The first column of `rows`, as strings.
std::set<string> Strings(const std::vector<std::vector<Value>> &rows);

//! The ids among `ids` that `from` (a ServiceNow table or query) has, 100 at a time: one IN list longer than the share of a URL
//! a filter may take would not be sent, and the whole table would be read.
//! `query`: the encoded query `from` runs. Each of its ^NQ groups carries the list, and all must fit the URL share a
//! pushed filter has: the chunks shrink with it. If not even one id fits, the query result is read once.
std::set<string> Present(Internal &sql, const string &from, const vector<string> &ids, const string &query = string(),
                         bool *read_once = nullptr);

} // namespace servicenow
} // namespace duckdb
