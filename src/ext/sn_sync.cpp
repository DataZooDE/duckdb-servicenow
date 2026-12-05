// servicenow_sync: an incremental mirror of a ServiceNow table into a table of any attached DuckDB database
// (docs/design/phase-10-mirror-governed-writes.md §1). One run = SQL on an internal connection, one transaction on the target.
#include "sn_sync.hpp"

#include "sn_catalog.hpp"
#include "sn_encode.hpp"
#include "sn_functions.hpp"
#include "sn_secret.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "duckdb_compat.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <random>
#include <thread>

namespace duckdb {
namespace servicenow {

namespace {

const char *const kSync = "servicenow_sync";

string Quote(const string &identifier) {
	return "\"" + StringUtil::Replace(identifier, "\"", "\"\"") + "\"";
}

string Literal(const string &text) {
	return "'" + StringUtil::Replace(text, "'", "''") + "'";
}

[[noreturn]] void SyncError(const string &text) {
	throw InvalidInputException("%s: %s", kSync, text);
}

struct SyncBind : public TableFunctionData {
	string catalog, table, query, deletes = "auto";
	string target_db, target_schema = "main", target_table, target_text;
	vector<string> fields; // empty: all
	interval_t overlap = interval_t {0, 0, 3600LL * 1000000};
	bool full = false;
	int64_t max_delete = -1; // -1: the guard
};

struct SyncState : public GlobalTableFunctionState {
	bool done = false;
};

//! The settings of the caller that a run must see on its internal connection.
const char *const kCopied[] = {"servicenow_allow_insecure_loopback", "servicenow_max_retries", "servicenow_ca_cert_file",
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

string NewRunId() {
	std::random_device device;
	char buf[17];
	snprintf(buf, sizeof(buf), "%08x%08x", device(), device());
	return buf;
}

unique_ptr<FunctionData> SyncBindFn(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
                                    duckdb_compat::BindNames &names) {
	auto bind = make_uniq<SyncBind>();
	if (input.inputs[0].IsNull() || input.inputs[1].IsNull()) {
		SyncError("the catalog and the table must not be NULL");
	}
	bind->catalog = input.inputs[0].ToString();
	bind->table = StringUtil::Lower(input.inputs[1].ToString());
	for (auto &kv : input.named_parameters) {
		auto key = StringUtil::Lower(duckdb_compat::Str(kv.first));
		auto &v = kv.second;
		if (v.IsNull()) {
			continue;
		}
		if (key == "target") {
			bind->target_text = v.ToString();
		} else if (key == "query") {
			bind->query = v.ToString();
		} else if (key == "fields") {
			for (auto &f : ListValue::GetChildren(v)) {
				bind->fields.push_back(StringUtil::Lower(f.ToString()));
			}
		} else if (key == "deletes") {
			bind->deletes = StringUtil::Lower(v.ToString());
			if (bind->deletes != "auto" && bind->deletes != "audit" && bind->deletes != "reconcile" && bind->deletes != "none") {
				SyncError("deletes is 'auto', 'audit', 'reconcile' or 'none', not '" + bind->deletes + "'");
			}
		} else if (key == "overlap") {
			bind->overlap = IntervalValue::Get(v);
		} else if (key == "full") {
			bind->full = BooleanValue::Get(v);
		} else if (key == "max_delete") {
			bind->max_delete = BigIntValue::Get(v);
		}
	}
	if (bind->target_text.empty()) {
		SyncError("name the target table: target := 'mydb.main." + bind->table + "'");
	}
	auto parts = StringUtil::Split(bind->target_text, '.');
	if (parts.size() == 3) {
		bind->target_db = parts[0], bind->target_schema = parts[1], bind->target_table = parts[2];
	} else if (parts.size() == 2) {
		bind->target_db = parts[0], bind->target_table = parts[1];
	} else if (parts.size() == 1) {
		bind->target_db = duckdb_compat::Str(DatabaseManager::GetDefaultDatabase(context)), bind->target_table = parts[0];
	} else {
		SyncError("the target is database.schema.table, not '" + bind->target_text + "'");
	}
	auto target_catalog = Catalog::GetCatalogEntry(context, duckdb_compat::Ident(bind->target_db));
	if (!target_catalog) {
		SyncError("the database '" + bind->target_db + "' of the target is not attached");
	}
	if (target_catalog->GetCatalogType() == "servicenow") {
		SyncError("the target must be a table in a DuckDB database, not in the ServiceNow catalog '" + bind->target_db + "'");
	}
	bind->target_text = bind->target_db + "." + bind->target_schema + "." + bind->target_table;
	types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BIGINT, LogicalType::BIGINT,
	         LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::BIGINT,
	         LogicalType::VARCHAR, LogicalType::TIMESTAMP_TZ, LogicalType::INTERVAL, LogicalType::BIGINT, LogicalType::VARCHAR};
	duckdb_compat::AssignBindNames(names, {"run_id", "target", "mode", "rows_read", "inserted", "updated", "unchanged", "left_query",
	                                       "deleted", "restored", "deletes_by", "watermark", "duration", "conversion_failures",
	                                       "note"});
	return std::move(bind);
}

unique_ptr<GlobalTableFunctionState> SyncInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<SyncState>();
}

struct RunResult {
	string run_id, mode = "incremental", deletes_by = "none", note;
	int64_t rows_read = 0, inserted = 0, updated = 0, unchanged = 0, left_query = 0, deleted = 0, restored = 0, failures = 0;
	Value watermark = Value(LogicalType::TIMESTAMP_TZ);
};

string Join(const vector<string> &list, const string &sep) {
	string out;
	for (auto &s : list) {
		out += (out.empty() ? "" : sep) + s;
	}
	return out;
}

Value Minus(const Value &ts, interval_t span_p) {
	const int64_t span = span_p.micros + (span_p.days + int64_t(span_p.months) * 30) * Interval::MICROS_PER_DAY;
	return Value::TIMESTAMPTZ(timestamp_tz_t(ts.GetValue<timestamp_tz_t>().value - span));
}

//! 'a','b',... in chunks that fit an encoded query.
vector<string> IdLists(const vector<Value> &ids, size_t per) {
	vector<string> out;
	string cur;
	size_t n = 0;
	for (auto &id : ids) {
		cur += (n ? "," : "") + id.ToString();
		if (++n == per) {
			out.push_back(cur);
			cur.clear();
			n = 0;
		}
	}
	if (n) {
		out.push_back(cur);
	}
	return out;
}

vector<Value> Column(const std::vector<std::vector<Value>> &rows) {
	vector<Value> out;
	for (auto &r : rows) {
		out.push_back(r[0]);
	}
	return out;
}

//! Deleted records (§1.3): proven by the audit where the user can read it, otherwise by comparing ids with the source.
void Deletes(Internal &sql, ClientContext &context, const SyncBind &b, const string &target, const string &source, const string &list,
             const Value &started_at, Value &audit_cursor, Value &last_reconcile, RunResult &out) {
	if (b.deletes == "none") {
		out.deletes_by = "none";
		return;
	}
	const auto secret = CredentialsOf(context, b.catalog).secret_name;
	bool compare = b.deletes == "reconcile";
	if (!compare) {
		const auto from = audit_cursor.IsNull() ? started_at : Minus(audit_cursor, b.overlap);
		string from_text;
		{
			string error;
			EncodeGlideDateTime(from.GetValue<timestamp_tz_t>().value, from_text, error);
		}
		const auto counted = sql.One("SELECT map_extract(headers, 'x-total-count')[1] FROM servicenow_request(" + Literal(b.catalog) +
		                             ", 'GET', '/api/now/table/sys_audit_delete', params := MAP {'sysparm_query': " +
		                             Literal("sys_created_on>=" + from_text) +
		                             ", 'sysparm_limit': '1', 'sysparm_fields': 'sys_id'})");
		const int64_t total = counted.IsNull() ? 0 : std::stoll(counted.ToString());
		sql.Run("CREATE OR REPLACE TEMP TABLE _sn_audit AS SELECT documentkey AS sys_id, sys_created_on FROM " + Quote(b.catalog) +
		        ".main.sys_audit_delete WHERE sys_created_on >= " + from.ToSQLString());
		const auto visible = sql.One("SELECT count(*) FROM _sn_audit").GetValue<int64_t>();
		if (visible < total) {
			const auto counts = "(" + std::to_string(total) + " deleted records counted, " + std::to_string(visible) + " visible)";
			if (b.deletes == "audit") {
				SyncError("the deleted records in sys_audit_delete are hidden from the user of secret '" + secret + "' " + counts +
				          "; deletes := 'auto' compares the mirror with the instance instead, or ask for read access to "
				          "sys_audit_delete");
			}
			out.note = "sys_audit_delete is hidden from the user of secret '" + secret + "' " + counts +
			           ": compared the mirror with the instance instead; read access to sys_audit_delete makes runs cheaper";
			compare = true;
		} else {
			out.deletes_by = "audit";
			// proven deletes, not read again in this run, and not back under the same sys_id
			auto candidates = Column(sql.Run("SELECT sys_id FROM " + target + " WHERE sys_id IN (SELECT sys_id FROM _sn_audit EXCEPT "
			                                 "SELECT sys_id FROM _sn_delta)"));
			vector<Value> gone;
			for (auto &ids : IdLists(candidates, 100)) {
				std::set<string> back;
				for (auto &v : Column(sql.Run("SELECT sys_id FROM servicenow_query(" + Literal(b.catalog) + ", " + Literal(b.table) +
				                              ", " + Literal("sys_idIN" + ids) + ")"))) {
					back.insert(v.ToString());
				}
				for (auto &id : StringUtil::Split(ids, ',')) {
					if (!back.count(id)) {
						gone.push_back(Value(id));
					}
				}
			}
			for (auto &ids : IdLists(gone, 500)) {
				string in;
				for (auto &id : StringUtil::Split(ids, ',')) {
					in += (in.empty() ? "" : ", ") + Literal(id);
				}
				sql.Run("DELETE FROM " + target + " WHERE sys_id IN (" + in + ")");
			}
			out.deleted = static_cast<int64_t>(gone.size());
			auto newest = sql.One("SELECT max(sys_created_on) FROM _sn_audit");
			if (!newest.IsNull()) {
				audit_cursor = newest;
			} else if (audit_cursor.IsNull()) {
				audit_cursor = started_at;
			}
			// the audit can miss deletes (tables without delete audit, cleanup jobs): compare once a week anyway
			const auto week = interval_t {0, 7, 0};
			compare = last_reconcile.IsNull() || Minus(started_at, week) > last_reconcile;
			if (!compare) {
				return;
			}
		}
	}
	// a complete id scan of the source, compared both ways
	out.deletes_by = "reconcile";
	sql.Run("CREATE OR REPLACE TEMP TABLE _sn_ids AS SELECT sys_id FROM " + source);
	const auto size = sql.One("SELECT count(*) FROM " + target).GetValue<int64_t>();
	sql.Run("CREATE OR REPLACE TEMP TABLE _sn_remove AS SELECT sys_id FROM " + target + " EXCEPT SELECT sys_id FROM _sn_ids");
	const auto remove = sql.One("SELECT count(*) FROM _sn_remove").GetValue<int64_t>();
	const int64_t limit = b.max_delete >= 0 ? b.max_delete : std::max<int64_t>((size * 5 + 99) / 100, 100);
	if (remove > limit) {
		SyncError("this run would remove " + std::to_string(remove) + " of " + std::to_string(size) + " records of " + b.target_text +
		          " (deleted in ServiceNow, or no longer visible to the user of secret '" + secret + "'); max_delete allows " +
		          std::to_string(limit) + ". Check the user's access, or allow it: max_delete := " + std::to_string(remove));
	}
	sql.Run("DELETE FROM " + target + " WHERE sys_id IN (SELECT sys_id FROM _sn_remove)");
	out.deleted += remove;
	auto missing = Column(sql.Run("SELECT sys_id FROM _sn_ids EXCEPT SELECT sys_id FROM " + target));
	for (auto &ids : IdLists(missing, 100)) {
		sql.Run("INSERT INTO " + target + " BY NAME SELECT " + list + " FROM servicenow_query(" + Literal(b.catalog) + ", " +
		        Literal(b.table) + ", " + Literal("sys_idIN" + ids) + ")");
	}
	out.restored = static_cast<int64_t>(missing.size());
	last_reconcile = started_at;
}

//! One run; throws on any error after rolling back.
RunResult Sync(ClientContext &context, const SyncBind &b) {
	RunResult out;
	out.run_id = NewRunId();
	Internal sql(context);
	const string db = Quote(b.target_db), schema = Quote(b.target_schema);
	const string target = db + "." + schema + "." + Quote(b.target_table);
	const string meta = db + "._servicenow";
	sql.Run("CREATE SCHEMA IF NOT EXISTS " + meta);
	sql.Run("CREATE TABLE IF NOT EXISTS " + meta +
	        ".sync_state (target VARCHAR, instance VARCHAR, \"table\" VARCHAR, query VARCHAR, fields VARCHAR, generation INTEGER, "
	        "watermark TIMESTAMPTZ, audit_cursor TIMESTAMPTZ, last_reconcile TIMESTAMPTZ, running_since TIMESTAMPTZ, run_id VARCHAR)");
	sql.Run("CREATE TABLE IF NOT EXISTS " + meta +
	        ".sync_runs (run_id VARCHAR, target VARCHAR, started TIMESTAMPTZ, finished TIMESTAMPTZ, mode VARCHAR, committed BOOLEAN, "
	        "rows_read BIGINT, inserted BIGINT, updated BIGINT, unchanged BIGINT, left_query BIGINT, deleted BIGINT, restored BIGINT, "
	        "deletes_by VARCHAR, watermark TIMESTAMPTZ, error VARCHAR, note VARCHAR)");

	// the columns: sys_id, sys_updated_on and the requested ones, with the live table's types as the instance has them now
	const string source_table = Quote(b.catalog) + ".main." + Quote(b.table);
	sql.Run("SELECT * FROM servicenow_refresh_metadata(" + Literal(b.catalog) + ", " + Literal(b.table) + ")");
	auto described = sql.Run("SELECT column_name, column_type FROM (DESCRIBE " + source_table + ")");
	vector<string> columns, types;
	std::map<string, string> available;
	for (auto &row : described) {
		available[row[0].ToString()] = row[1].ToString();
	}
	vector<string> wanted = b.fields;
	if (wanted.empty()) {
		for (auto &row : described) {
			wanted.push_back(row[0].ToString());
		}
	}
	for (auto required : {"sys_id", "sys_updated_on"}) {
		if (std::find(wanted.begin(), wanted.end(), required) == wanted.end()) {
			wanted.insert(wanted.begin(), required);
		}
	}
	for (auto &w : wanted) {
		if (!available.count(w)) {
			SyncError(b.table + " has no field '" + w + "'");
		}
		columns.push_back(w);
		types.push_back(available[w]);
	}
	vector<string> dropped; // in the target, gone from ServiceNow: kept, NULL from now on
	string fields_text = "[" + Join(b.fields, ", ") + "]";

	// state: one row per target, for one table, query and field list
	auto state = sql.Run("SELECT \"table\", query, fields, watermark, generation, audit_cursor, last_reconcile FROM " + meta +
	                     ".sync_state WHERE target = " +
	                     Literal(b.target_text));
	Value watermark(LogicalType::TIMESTAMP_TZ), audit_cursor(LogicalType::TIMESTAMP_TZ), last_reconcile(LogicalType::TIMESTAMP_TZ);
	int32_t generation = 1;
	if (!state.empty() && !b.full) {
		auto table = state[0][0].ToString(), query = state[0][1].ToString(), fields = state[0][2].ToString();
		if (table != b.table || query != b.query) {
			SyncError(b.target_text + " mirrors " + table + (query.empty() ? "" : " with query '" + query + "'") + ", not " + b.table +
			          (b.query.empty() ? "" : " with query '" + b.query + "'") + "; use another target, or full := true to load it anew");
		}
		if (fields != fields_text) {
			SyncError(b.target_text + " mirrors " + table + " with the fields " + (fields == "[]" ? "all" : fields) + ", not " +
			          (b.fields.empty() ? "all" : fields_text) + "; use another target, or full := true to load it anew");
		}
		watermark = state[0][3];
		generation = state[0][4].GetValue<int32_t>();
		audit_cursor = state[0][5];
		last_reconcile = state[0][6];
	} else if (!state.empty()) {
		generation = state[0][4].GetValue<int32_t>() + 1;
	}

	const auto started_at = Value::TIMESTAMPTZ(timestamp_tz_t(Timestamp::GetCurrentTimestamp()));
	// claim the target in a short transaction of its own: a second run fails instead of mixing two
	sql.Run("BEGIN");
	bool placeholder = false;
	try {
		auto running = sql.Run("SELECT running_since, run_id FROM " + meta + ".sync_state WHERE target = " + Literal(b.target_text));
		if (!running.empty() && !running[0][0].IsNull() && running[0][0] > Minus(started_at, interval_t {0, 0, 6LL * 3600 * 1000000})) {
			SyncError("another run on " + b.target_text + " is in progress (run " + running[0][1].ToString() + ", since " +
			          running[0][0].ToString() + "); try again when it ends. If that run was killed: UPDATE " + b.target_db +
			          "._servicenow.sync_state SET running_since = NULL WHERE target = '" + b.target_text + "'");
		}
		if (running.empty()) {
			placeholder = true;
			sql.Run("INSERT INTO " + meta + ".sync_state (target, \"table\", query, fields, generation) VALUES (" +
			        Literal(b.target_text) + ", " + Literal(b.table) + ", " + Literal(b.query) + ", " + Literal(fields_text) + ", " +
			        std::to_string(generation) + ")");
		}
		sql.Run("UPDATE " + meta + ".sync_state SET running_since = " + started_at.ToSQLString() + ", run_id = " + Literal(out.run_id) +
		        " WHERE target = " + Literal(b.target_text));
		sql.Run("COMMIT");
	} catch (...) {
		try {
			sql.Run("ROLLBACK");
		} catch (...) {
		}
		throw;
	}
	sql.Run("BEGIN");
	try {
		if (b.full) {
			sql.Run("DROP TABLE IF EXISTS " + target);
		}
		const bool exists = sql.One("SELECT count(*) FROM duckdb_tables() WHERE database_name = " + Literal(b.target_db) +
		                            " AND schema_name = " + Literal(b.target_schema) + " AND table_name = " +
		                            Literal(b.target_table))
		                        .GetValue<int64_t>() > 0;
		if (!exists) {
			string ddl;
			for (idx_t i = 0; i < columns.size(); i++) {
				ddl += (i ? ", " : "") + Quote(columns[i]) + " " + types[i];
			}
			sql.Run("CREATE TABLE " + target + " (" + ddl + ")");
		}
		vector<string> added;
		if (exists) { // compared by name: a field added in ServiceNow is added here, a changed type is an error
			std::map<string, string> have;
			for (auto &row : sql.Run("SELECT column_name, data_type FROM duckdb_columns() WHERE database_name = " + Literal(b.target_db) +
			                         " AND schema_name = " + Literal(b.target_schema) + " AND table_name = " +
			                         Literal(b.target_table))) {
				have[row[0].ToString()] = row[1].ToString();
			}
			for (idx_t i = 0; i < columns.size(); i++) {
				auto it = have.find(columns[i]);
				if (it == have.end()) {
					sql.Run("ALTER TABLE " + target + " ADD COLUMN " + Quote(columns[i]) + " " + types[i]);
					added.push_back(columns[i]);
				} else if (it->second != types[i]) {
					SyncError(b.table + "." + columns[i] + " is " + types[i] + " in ServiceNow now, " + it->second + " in " +
					          b.target_text + "; re-create the target with full := true");
				}
			}
			for (auto &h : have) {
				if (std::find(columns.begin(), columns.end(), h.first) == columns.end() && b.fields.empty()) {
					dropped.push_back(h.first);
				}
			}
		}
		if (!exists || sql.One("SELECT count(*) FROM " + target).GetValue<int64_t>() == 0) {
			watermark = Value(LogicalType::TIMESTAMP_TZ); // a missing or empty target is loaded in full
		}
		out.mode = watermark.IsNull() ? "full" : "incremental";

		string list;
		for (auto &c : columns) {
			list += (list.empty() ? "" : ", ") + Quote(c);
		}
		const string source = b.query.empty() ? source_table
		                                      : "servicenow_query(" + Literal(b.catalog) + ", " + Literal(b.table) + ", " +
		                                            Literal(b.query) + ")";
		string where;
		if (!watermark.IsNull()) { // computed here: TIMESTAMPTZ arithmetic in SQL would need ICU
			const int64_t span = b.overlap.micros + (b.overlap.days + int64_t(b.overlap.months) * 30) * Interval::MICROS_PER_DAY;
			const auto from = Value::TIMESTAMPTZ(timestamp_tz_t(watermark.GetValue<timestamp_tz_t>().value - span));
			where = " WHERE sys_updated_on >= " + from.ToSQLString();
		}
		sql.Run("CREATE OR REPLACE TEMP TABLE _sn_delta AS SELECT " + list + " FROM " + source + where +
		        " QUALIFY row_number() OVER (PARTITION BY sys_id ORDER BY sys_updated_on DESC NULLS LAST) = 1");
		out.rows_read = sql.One("SELECT count(*) FROM _sn_delta").GetValue<int64_t>();
		string same;
		for (auto &c : columns) {
			same += (same.empty() ? "" : " AND ") + string("d.") + Quote(c) + " IS NOT DISTINCT FROM t." + Quote(c);
		}
		auto counts = sql.Run("SELECT count(t.sys_id), count(t.sys_id) FILTER (WHERE " + same + ") FROM _sn_delta d LEFT JOIN " +
		                      target + " t ON t.sys_id = d.sys_id");
		const auto existing = counts[0][0].GetValue<int64_t>();
		out.unchanged = counts[0][1].GetValue<int64_t>();
		out.updated = existing - out.unchanged;
		out.inserted = out.rows_read - existing;
		sql.Run("DELETE FROM " + target + " USING _sn_delta WHERE " + target + ".sys_id = _sn_delta.sys_id");
		sql.Run("INSERT INTO " + target + " BY NAME SELECT " + list + " FROM _sn_delta");

		if (!added.empty() && out.mode == "incremental") { // every record gets the new columns, not only those updated later
			string cols = "sys_id";
			string set;
			for (auto &a : added) {
				cols += ", " + Quote(a);
				set += (set.empty() ? "" : ", ") + Quote(a) + " = _sn_fill." + Quote(a);
			}
			sql.Run("CREATE OR REPLACE TEMP TABLE _sn_fill AS SELECT " + cols + " FROM " + source);
			sql.Run("UPDATE " + target + " SET " + set + " FROM _sn_fill WHERE " + target + ".sys_id = _sn_fill.sys_id");
			out.note += string(out.note.empty() ? "" : "; ") + "added " + Join(added, ", ") + " and filled them for every record";
		}
		if (!dropped.empty()) {
			out.note += string(out.note.empty() ? "" : "; ") + Join(dropped, ", ") +
			            " no longer in ServiceNow: the columns stay, NULL for records read from now on";
		}
		if (out.mode == "incremental") {
			// records updated in the window that the query no longer matches
			if (!b.query.empty()) {
				sql.Run("CREATE OR REPLACE TEMP TABLE _sn_window AS SELECT sys_id FROM " + source_table + where);
				out.left_query = sql.One("SELECT count(*) FROM " + target + " WHERE sys_id IN (SELECT sys_id FROM _sn_window EXCEPT "
				                         "SELECT sys_id FROM _sn_delta)")
				                     .GetValue<int64_t>();
				sql.Run("DELETE FROM " + target + " WHERE sys_id IN (SELECT sys_id FROM _sn_window EXCEPT SELECT sys_id FROM _sn_delta)");
			}
			Deletes(sql, context, b, target, source, list, started_at, audit_cursor, last_reconcile, out);
		} else {
			audit_cursor = started_at; // a full load needs no deletes; the audit is read from here on
			last_reconcile = started_at;
		}

		// the new watermark: the newest record read, never lower than before
		auto newest = sql.One("SELECT max(sys_updated_on) FROM " + target);
		if (!newest.IsNull() && (watermark.IsNull() || newest > watermark)) {
			watermark = newest;
		}
		out.watermark = watermark;
		sql.Run("DELETE FROM " + meta + ".sync_state WHERE target = " + Literal(b.target_text));
		sql.Run("INSERT INTO " + meta + ".sync_state VALUES (" + Literal(b.target_text) + ", NULL, " + Literal(b.table) + ", " +
		        Literal(b.query) + ", " + Literal(fields_text) + ", " + std::to_string(generation) + ", " +
		        watermark.ToSQLString() + ", " + audit_cursor.ToSQLString() + ", " + last_reconcile.ToSQLString() + ", NULL, NULL)");
		const auto finished_at = Value::TIMESTAMPTZ(timestamp_tz_t(Timestamp::GetCurrentTimestamp()));
		sql.Run("INSERT INTO " + meta + ".sync_runs VALUES (" + Literal(out.run_id) + ", " + Literal(b.target_text) + ", " +
		        started_at.ToSQLString() + ", " + finished_at.ToSQLString() + ", " + Literal(out.mode) + ", true, " +
		        std::to_string(out.rows_read) + ", " + std::to_string(out.inserted) + ", " + std::to_string(out.updated) + ", " +
		        std::to_string(out.unchanged) + ", " + std::to_string(out.left_query) + ", " + std::to_string(out.deleted) + ", " +
		        std::to_string(out.restored) + ", " + Literal(out.deletes_by) + ", " + watermark.ToSQLString() + ", NULL, " +
		        Literal(out.note) + ")");
		sql.Run("COMMIT");
	} catch (std::exception &e) {
		const string error = ErrorData(e).RawMessage();
		try {
			sql.Run("ROLLBACK", false);
		} catch (...) {
		}
		try { // the target and its state stay as they were; the claim is released and the failure logged, also after Ctrl-C
			sql.Run("BEGIN", false);
			if (placeholder) {
				sql.Run("DELETE FROM " + meta + ".sync_state WHERE target = " + Literal(b.target_text) + " AND run_id = " +
				            Literal(out.run_id),
				        false);
			} else {
				sql.Run("UPDATE " + meta + ".sync_state SET running_since = NULL, run_id = NULL WHERE target = " +
				            Literal(b.target_text) + " AND run_id = " + Literal(out.run_id),
				        false);
			}
			const auto finished_at = Value::TIMESTAMPTZ(timestamp_tz_t(Timestamp::GetCurrentTimestamp()));
			sql.Run("INSERT INTO " + meta + ".sync_runs (run_id, target, started, finished, mode, committed, error) VALUES (" +
			            Literal(out.run_id) + ", " + Literal(b.target_text) + ", " + started_at.ToSQLString() + ", " +
			            finished_at.ToSQLString() + ", " + Literal(out.mode) + ", false, " + Literal(error) + ")",
			        false);
			sql.Run("COMMIT", false);
		} catch (...) {
		}
		throw;
	}
	return out;
}

void SyncScan(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &bind = input.bind_data->Cast<SyncBind>();
	auto &state = input.global_state->Cast<SyncState>();
	if (state.done) {
		duckdb_compat::SetChildCardinality(output, 0);
		return;
	}
	state.done = true;
	if (!context.transaction.IsAutoCommit()) {
		SyncError("servicenow_sync commits on its own; run it outside BEGIN ... COMMIT");
	}
	const auto started = std::chrono::steady_clock::now();
	auto r = Sync(context, bind);
	const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started).count();
	vector<Value> row = {Value(r.run_id),
	                     Value(bind.target_text),
	                     Value(r.mode),
	                     Value::BIGINT(r.rows_read),
	                     Value::BIGINT(r.inserted),
	                     Value::BIGINT(r.updated),
	                     Value::BIGINT(r.unchanged),
	                     Value::BIGINT(r.left_query),
	                     Value::BIGINT(r.deleted),
	                     Value::BIGINT(r.restored),
	                     Value(r.deletes_by),
	                     r.watermark,
	                     Value::INTERVAL(interval_t {0, 0, micros}),
	                     Value::BIGINT(r.failures),
	                     r.note.empty() ? Value() : Value(r.note)};
	for (idx_t i = 0; i < row.size(); i++) {
		output.SetValue(i, 0, row[i]);
	}
	duckdb_compat::SetChildCardinality(output, 1);
}

} // namespace

void RegisterSync(ExtensionLoader &loader) {
	TableFunction sync(kSync, {LogicalType::VARCHAR, LogicalType::VARCHAR}, SyncScan, SyncBindFn, SyncInit);
	duckdb_compat::AddNamedParameter(sync, "target", LogicalType::VARCHAR);
	duckdb_compat::AddNamedParameter(sync, "query", LogicalType::VARCHAR);
	duckdb_compat::AddNamedParameter(sync, "fields", LogicalType::LIST(LogicalType::VARCHAR));
	duckdb_compat::AddNamedParameter(sync, "deletes", LogicalType::VARCHAR);
	duckdb_compat::AddNamedParameter(sync, "overlap", LogicalType::INTERVAL);
	duckdb_compat::AddNamedParameter(sync, "full", LogicalType::BOOLEAN);
	duckdb_compat::AddNamedParameter(sync, "max_delete", LogicalType::BIGINT);
	CreateTableFunctionInfo info(Named(sync, {"catalog", "table"}));
	FunctionDescription d;
	d.parameter_names = {"catalog", "table"};
	d.description = "servicenow_sync(catalog, table, target := 'db.schema.table', query, fields, deletes, overlap, full, max_delete): "
	                "an incremental mirror of a ServiceNow table into a table of any attached DuckDB database. Each run reads what "
	                "changed since the last one and commits on its own; the state is kept in the target database (_servicenow).";
	d.examples = {"CALL servicenow_sync('sn', 'incident', target := 'lake.main.incident')"};
	d.categories = {"servicenow"};
	info.descriptions.push_back(std::move(d));
	loader.RegisterFunction(std::move(info));
}

} // namespace servicenow
} // namespace duckdb
