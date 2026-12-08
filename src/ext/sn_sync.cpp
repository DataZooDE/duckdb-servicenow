// servicenow_sync: an incremental mirror of a ServiceNow table into a table of any attached DuckDB database
// (docs/design/mirror-governed-writes.md). One run = SQL on an internal connection, one transaction on the target.
#include "sn_sync.hpp"

#include "sn_catalog.hpp"
#include "sn_encode.hpp"
#include "sn_functions.hpp"
#include "sn_encoded_query.hpp"
#include "sn_http.hpp"
#include "sn_scan.hpp"
#include "sn_url.hpp"
#include "sn_secret.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/time.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "duckdb_compat.hpp"

#include <atomic>
#include "yyjson.hpp"

#include <chrono>
#include <condition_variable>
#include <random>
#include <thread>

using namespace duckdb_yyjson; // NOLINT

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

//! Two runs that touch the same catalog entries or key at once: one of them loses with this.
bool IsRaceLoss(const std::exception &e) {
	const string what = StringUtil::Lower(e.what());
	return what.find("write-write conflict") != string::npos || what.find("conflict on") != string::npos ||
	       what.find("duplicate key") != string::npos;
}

struct SyncBind : public TableFunctionData {
	string catalog, table, query, deletes = "auto";
	string target_db, target_schema = "main", target_table, target_text;
	vector<string> fields; // empty: all
	interval_t overlap = interval_t {0, 0, 3600LL * 1000000};
	bool full = false;
	int64_t max_delete = -1; // -1: the guard
	//! 'auto' compares all sys_ids this often even when the audit is readable; unset (NULL): never by schedule
	bool reconcile_scheduled = true;
	interval_t reconcile_every = interval_t {0, 7, 0};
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
		if (key == "reconcile_every" && v.IsNull()) {
			bind->reconcile_scheduled = false; // NULL means never, not the default
			continue;
		}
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
			bind->deletes = StringUtil::Lower(v.ToString()); // checked when the run starts: a macro binds a placeholder here
		} else if (key == "overlap") {
			bind->overlap = IntervalValue::Get(v);
		} else if (key == "full") {
			bind->full = BooleanValue::Get(v);
		} else if (key == "max_delete") {
			bind->max_delete = BigIntValue::Get(v);
		} else if (key == "reconcile_every") {
			bind->reconcile_every = IntervalValue::Get(v); // checked when the run starts, as overlap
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

//! A claim older than this belongs to a run that was killed.
const interval_t kStaleClaim = interval_t {0, 0, 6LL * 3600 * 1000000};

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

Value Least(const Value &a, const Value &b) {
	return a.IsNull() ? b : b.IsNull() ? a : (a < b ? a : b);
}

Value Greatest(const Value &a, const Value &b) {
	return a.IsNull() ? b : b.IsNull() ? a : (a > b ? a : b);
}

vector<Value> Column(const std::vector<std::vector<Value>> &rows) {
	vector<Value> out;
	for (auto &r : rows) {
		out.push_back(r[0]);
	}
	return out;
}

//! 'a', 'b', ... as an SQL list, only of well-formed sys_ids.
string InList(const vector<string> &ids) {
	string in;
	for (auto &id : ids) {
		if (IsSysId(id)) {
			in += (in.empty() ? "" : ", ") + Literal(id);
		}
	}
	return in.empty() ? "NULL" : in;
}

//! The instance's clock: the Date header of a small answer (the HTTP date of RFC 9110). NULL if it cannot be read.
Value ServerTime(Internal &sql, const string &catalog) {
	try {
		auto date = sql.One("SELECT map_extract(headers, 'date')[1] FROM servicenow_request(" + Literal(catalog) +
		                    ", 'GET', '/api/now/table/sys_user', params := MAP {'sysparm_limit': '1', 'sysparm_fields': 'sys_id'})");
		if (date.IsNull()) {
			return Value(LogicalType::TIMESTAMP_TZ);
		}
		static const char *months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
		char mon[4] = {0};
		int d, y, h, mi, sec;
		if (sscanf(date.ToString().c_str(), "%*3s, %d %3s %d %d:%d:%d", &d, mon, &y, &h, &mi, &sec) != 6) {
			return Value(LogicalType::TIMESTAMP_TZ);
		}
		for (int m = 0; m < 12; m++) {
			if (string(mon) == months[m]) {
				auto ts = Timestamp::FromDatetime(Date::FromDate(y, m + 1, d), Time::FromTime(h, mi, sec, 0));
				return Value::TIMESTAMPTZ(timestamp_tz_t(ts));
			}
		}
	} catch (std::exception &) {
	}
	return Value(LogicalType::TIMESTAMP_TZ);
}

//! Everything a run would remove from the target, with the reason, before anything is removed (§1.3).
struct Removals {
	std::set<string> left_query, audit, compared;
	vector<string> restore;
	size_t Total() const {
		std::set<string> all(left_query.begin(), left_query.end());
		all.insert(audit.begin(), audit.end());
		all.insert(compared.begin(), compared.end());
		return all.size();
	}
};

std::set<string> Strings(const std::vector<std::vector<Value>> &rows);

//! The ids among `ids` that `from` (a ServiceNow table or query) has, 100 at a time: one IN list longer than the share of a URL
//! a filter may take would not be sent, and the whole table would be read.
//! `query`: the encoded query `from` runs. Each of its ^NQ groups carries the list, and all must fit the URL share a
//! pushed filter has: the chunks shrink with it. If not even one id fits, the query result is read once.
std::set<string> Present(Internal &sql, const string &from, const vector<string> &ids, const string &query = string(),
                         bool *read_once = nullptr) {
	std::set<string> out;
	const size_t groups = query.empty() ? 1 : MaxValue<size_t>(1, QueryGroups(query).size());
	const size_t per_id = UrlEncode("," + string(32, 'f')).size() * groups;
	const size_t fixed = UrlEncode(query).size() + (UrlEncode("^sys_idIN").size() + 8) * groups + 64; // and ORDERBY, keys
	if (fixed + per_id > kMaxQueryBytes) {
		if (read_once) {
			*read_once = true;
		}
		std::set<string> wanted(ids.begin(), ids.end());
		for (auto &id : Strings(sql.Run("SELECT sys_id FROM " + from))) {
			if (wanted.count(id)) {
				out.insert(id);
			}
		}
		return out;
	}
	const size_t step = MinValue<size_t>(100, (kMaxQueryBytes - fixed) / per_id);
	for (size_t i = 0; i < ids.size(); i += step) {
		vector<string> chunk(ids.begin() + i, ids.begin() + MinValue<size_t>(ids.size(), i + step));
		for (auto &id : Strings(sql.Run("SELECT sys_id FROM " + from + " WHERE sys_id IN (" + InList(chunk) + ")"))) {
			out.insert(id);
		}
	}
	return out;
}

std::set<string> Strings(const std::vector<std::vector<Value>> &rows) {
	std::set<string> out;
	for (auto &r : rows) {
		out.insert(r[0].ToString());
	}
	return out;
}

//! The audit, if the user can read all of it since `from`: the deleted ids. Throws nothing; false if unreadable, with why.
bool ReadAudit(Internal &sql, const string &catalog, const Value &from, string &why) {
	string from_text, error;
	if (!EncodeGlideDateTime(from.GetValue<timestamp_tz_t>().value, from_text, error)) {
		why = error;
		return false;
	}
	try {
		// one counted request: the deletes since `from` and their total, hidden ones included. All of them fit one page
		// almost always (the window is a run plus the overlap); otherwise the catalog reads them page by page.
		auto answer = sql.Run("SELECT http_status, map_extract(headers, 'x-total-count')[1], body::VARCHAR FROM servicenow_request(" +
		                      Literal(catalog) + ", 'GET', '/api/now/table/sys_audit_delete', params := MAP {'sysparm_query': " +
		                      Literal("sys_created_on>=" + from_text + "^ORDERBYsys_id") +
		                      ", 'sysparm_limit': '1000', 'sysparm_fields': 'documentkey,sys_created_on', 'sysparm_no_count': 'false'})");
		const auto status = answer.empty() || answer[0][0].IsNull() ? 0 : answer[0][0].GetValue<int32_t>();
		const string count = answer.empty() || answer[0][1].IsNull() ? string() : answer[0][1].ToString();
		const bool numeric = !count.empty() && count.find_first_not_of("0123456789") == string::npos && count.size() < 18;
		if (status != 200 || !numeric) {
			why = "the request for sys_audit_delete was answered " + std::to_string(status);
			return false;
		}
		const auto total = std::stoll(count);
		vector<std::pair<string, string>> rows; // documentkey, sys_created_on
		bool complete = false;
		if (total <= 1000 && !answer[0][2].IsNull()) {
			const auto body = answer[0][2].ToString();
			auto doc = yyjson_read(body.data(), body.size(), 0);
			auto result = doc ? yyjson_obj_get(yyjson_doc_get_root(doc), "result") : nullptr;
			if (result && yyjson_is_arr(result)) {
				complete = true;
				size_t i, n;
				yyjson_val *row;
				yyjson_arr_foreach(result, i, n, row) {
					auto key = yyjson_obj_get(row, "documentkey"), at = yyjson_obj_get(row, "sys_created_on");
					if (!key || !at || !yyjson_is_str(key) || !yyjson_is_str(at)) {
						complete = false;
						break;
					}
					rows.emplace_back(yyjson_get_str(key), yyjson_get_str(at));
				}
			}
			if (doc) {
				yyjson_doc_free(doc);
			}
		}
		if (complete) {
			sql.Run("CREATE OR REPLACE TEMP TABLE _sn_audit (sys_id VARCHAR, sys_created_on TIMESTAMPTZ)");
			for (size_t i = 0; i < rows.size(); i += 200) {
				string values;
				for (size_t j = i; j < MinValue<size_t>(rows.size(), i + 200); j++) {
					values += (values.empty() ? "" : ", ") + string("(") + Literal(rows[j].first) + ", " +
					          Literal(rows[j].second + "+00") + "::TIMESTAMPTZ)";
				}
				sql.Run("INSERT INTO _sn_audit VALUES " + values);
			}
		} else {
			sql.Run("CREATE OR REPLACE TEMP TABLE _sn_audit AS SELECT documentkey AS sys_id, sys_created_on FROM " + Quote(catalog) +
			        ".main.sys_audit_delete WHERE sys_created_on >= " + from.ToSQLString());
		}
		const auto visible = sql.One("SELECT count(*) FROM _sn_audit").GetValue<int64_t>();
		if (visible < total) {
			why = "sys_audit_delete is hidden (" + count + " deleted records counted, " + std::to_string(visible) + " visible)";
			return false;
		}
		return true;
	} catch (InterruptException &) {
		throw;
	} catch (std::exception &e) {
		why = "sys_audit_delete could not be read: " + ErrorData(e).RawMessage();
		return false;
	}
}

void FindRemovals(Internal &sql, ClientContext &context, const SyncBind &b, const string &target, const string &source_table,
                  const string &source, const string &window, const Value &server_now, Value &audit_cursor, Value &last_reconcile,
                  RunResult &out, Removals &r) {
	// records updated in the window that the query no longer matches: confirmed against the query once more
	if (!b.query.empty()) {
		auto candidates = Strings(sql.Run("SELECT sys_id FROM " + target + " WHERE sys_id IN (SELECT sys_id FROM " + source_table + window +
		                                  " EXCEPT SELECT sys_id FROM _sn_delta)"));
		if (!candidates.empty()) {
			vector<string> ids(candidates.begin(), candidates.end());
			bool read_once = false;
			auto present = Present(sql, source, ids, b.query, &read_once);
			if (read_once) {
				out.note += string(out.note.empty() ? "" : "; ") +
				            "the query is too long to check records that left it by sys_id, so its whole result was read once: "
				            "a shorter query makes runs cheaper";
			}
			for (auto &still : present) {
				candidates.erase(still);
			}
		}
		r.left_query = candidates;
	}
	if (b.deletes == "none") {
		out.deletes_by = "none";
		return;
	}
	const auto secret = CredentialsOf(context, b.catalog).secret_name;
	bool compare = b.deletes == "reconcile";
	if (!compare) {
		string why;
		const auto from = audit_cursor.IsNull() ? Minus(server_now, b.overlap) : Minus(audit_cursor, b.overlap);
		if (!ReadAudit(sql, b.catalog, from, why)) {
			if (b.deletes == "audit") {
				SyncError("deletes := 'audit', but for the user of secret '" + secret + "', " + why +
				          "; deletes := 'auto' compares the mirror with the instance instead, or ask for read access to "
				          "sys_audit_delete");
			}
			out.note += string(out.note.empty() ? "" : "; ") + "for the user of secret '" + secret + "', " + why +
			           ": compared the mirror with the instance instead; read access to sys_audit_delete makes runs cheaper";
			compare = true;
		} else {
			out.deletes_by = "audit";
			// deleted records that this run did not read again and that do not exist under the same sys_id
			auto candidates = Strings(sql.Run("SELECT sys_id FROM " + target + " WHERE sys_id IN (SELECT sys_id FROM _sn_audit EXCEPT "
			                                  "SELECT sys_id FROM _sn_delta)"));
			if (!candidates.empty()) {
				vector<string> ids(candidates.begin(), candidates.end());
				for (auto &back : Present(sql, source_table, ids)) {
					candidates.erase(back);
				}
			}
			r.audit = candidates;
			audit_cursor = Least(Greatest(audit_cursor, sql.One("SELECT max(sys_created_on) FROM _sn_audit")), server_now);
			if (audit_cursor.IsNull()) {
				audit_cursor = server_now;
			}
			// the audit misses some deletes (tables without delete audit, cleanup jobs): 'auto' compares once a week anyway
			compare = b.deletes == "auto" && b.reconcile_scheduled &&
			          (last_reconcile.IsNull() || Minus(server_now, b.reconcile_every) >= last_reconcile);
		}
	}
	if (!compare) {
		return;
	}
	out.deletes_by = "reconcile";
	sql.Run("CREATE OR REPLACE TEMP TABLE _sn_ids AS SELECT sys_id FROM " + source);
	r.compared = Strings(sql.Run("SELECT sys_id FROM " + target + " EXCEPT SELECT sys_id FROM _sn_ids EXCEPT SELECT sys_id FROM _sn_delta"));
	for (auto &id : Strings(sql.Run("SELECT sys_id FROM _sn_ids EXCEPT SELECT sys_id FROM " + target + " EXCEPT SELECT sys_id FROM _sn_delta"))) {
		r.restore.push_back(id);
	}
	last_reconcile = server_now;
}

//! One run; throws on any error after rolling back.
RunResult Sync(ClientContext &context, const SyncBind &b) {
	if (b.deletes != "auto" && b.deletes != "audit" && b.deletes != "reconcile" && b.deletes != "none") {
		SyncError("deletes is 'auto', 'audit', 'reconcile' or 'none', not '" + b.deletes + "'");
	}
	if (b.overlap.months < 0 || b.overlap.days < 0 || b.overlap.micros < 0) {
		SyncError("overlap must not be negative");
	}
	if (b.reconcile_every.months < 0 || b.reconcile_every.days < 0 || b.reconcile_every.micros < 0) {
		SyncError("reconcile_every must not be negative; NULL never compares by schedule");
	}
	RunResult out;
	out.run_id = NewRunId();
	auto creds = CredentialsOf(context, b.catalog);
	if (creds.kind == AuthKind::OAUTH_AUTHORIZATION_CODE) { // the login as it is now, not as it was at ATTACH
		auto now = ResolveCredentials(context, creds.secret_name);
		CheckSameLogin(creds, now);
		creds = now;
	}
	const string instance = creds.instance, user = Principal(creds);
	const string key = StringUtil::Lower(b.target_text);
	Internal sql(context);
	const string db = Quote(b.target_db), schema = Quote(b.target_schema);
	const string target = db + "." + schema + "." + Quote(b.target_table);
	const string meta = db + "._servicenow";
	// idempotent setup: a concurrent first run may create the same entries; retry after it committed
	auto setup = [&](const string &statement) {
		for (int attempt = 0;; attempt++) {
			try {
				sql.Run(statement);
				return;
			} catch (InterruptException &) {
				throw;
			} catch (std::exception &e) {
				if (!IsRaceLoss(e) || attempt == 20) {
					throw;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(10 * (attempt + 1)));
			}
		}
	};
	setup("CREATE SCHEMA IF NOT EXISTS " + meta);
	const string state_columns =
	    " (instance VARCHAR, \"user\" VARCHAR, \"table\" VARCHAR, query VARCHAR, fields VARCHAR, generation INTEGER, watermark "
	    "TIMESTAMPTZ, audit_cursor TIMESTAMPTZ, last_reconcile TIMESTAMPTZ, running_since TIMESTAMPTZ, run_id VARCHAR)";
	try { // a key makes two first runs collide; DuckLake has none, there the claim below decides
		setup("CREATE TABLE IF NOT EXISTS " + meta + ".sync_state (target VARCHAR PRIMARY KEY," + state_columns.substr(2));
	} catch (InterruptException &) {
		throw;
	} catch (std::exception &e) {
		if (IsRaceLoss(e)) {
			throw; // never fall back to a table without the key because of a race
		}
		setup("CREATE TABLE IF NOT EXISTS " + meta + ".sync_state (target VARCHAR," + state_columns.substr(2));
	}
	setup("CREATE TABLE IF NOT EXISTS " + meta +
	        ".sync_runs (run_id VARCHAR, target VARCHAR, started TIMESTAMPTZ, finished TIMESTAMPTZ, mode VARCHAR, committed BOOLEAN, "
	        "rows_read BIGINT, inserted BIGINT, updated BIGINT, unchanged BIGINT, left_query BIGINT, deleted BIGINT, restored BIGINT, "
	        "deletes_by VARCHAR, watermark TIMESTAMPTZ, error VARCHAR, note VARCHAR)");

	const string source_table = Quote(b.catalog) + ".main." + Quote(b.table);
	sql.Run("SELECT * FROM servicenow_refresh_metadata(" + Literal(b.catalog) + ", " + Literal(b.table) + ")");
	std::map<string, string> available;
	vector<string> all_fields;
	for (auto &row : sql.Run("SELECT column_name, column_type FROM (DESCRIBE " + source_table + ")")) {
		available[row[0].ToString()] = row[1].ToString();
		all_fields.push_back(row[0].ToString());
	}
	const string fields_text = "[" + Join(b.fields, ", ") + "]";
	const auto started_at = Value::TIMESTAMPTZ(timestamp_tz_t(Timestamp::GetCurrentTimestamp()));
	auto server_now = ServerTime(sql, b.catalog);
	if (server_now.IsNull()) {
		server_now = started_at;
	}
	auto target_exists = [&]() {
		return sql.TableExists(b.target_db, b.target_schema, b.target_table);
	};

	// --- claim the target in a short transaction of its own; the state is read there too
	Value watermark(LogicalType::TIMESTAMP_TZ), audit_cursor(LogicalType::TIMESTAMP_TZ), last_reconcile(LogicalType::TIMESTAMP_TZ);
	int32_t generation = 1;
	bool placeholder = false, claimed = false;
	try {
		sql.Run("BEGIN");
		auto state = sql.Run("SELECT instance, \"user\", \"table\", query, fields, generation, watermark, audit_cursor, last_reconcile, "
		                     "running_since, run_id FROM " + meta + ".sync_state WHERE target = " + Literal(key));
		if (state.empty() && target_exists()) {
			SyncError(b.target_text + " exists and is not a mirror (no state in " + b.target_db +
			          "._servicenow.sync_state); choose another target, or drop it yourself");
		}
		if (!state.empty()) {
			auto &st = state[0];
			if (!st[9].IsNull() && st[9] > Minus(started_at, kStaleClaim)) {
				SyncError("another run on " + b.target_text + " is in progress (run " + st[10].ToString() + ", since " + st[9].ToString() +
				          "); try again when it ends. If that run was killed: UPDATE " + b.target_db +
				          "._servicenow.sync_state SET running_since = NULL WHERE target = " + Literal(key));
			}
			generation = st[5].IsNull() ? 1 : st[5].GetValue<int32_t>();
			if (b.full) {
				generation++;
			} else {
				const string was = st[2].ToString() + " of " + st[0].ToString() + " as " + st[1].ToString();
				const string now = b.table + " of " + instance + " as " + user;
				if (st[0].ToString() != instance || st[1].ToString() != user || st[2].ToString() != b.table) {
					SyncError(b.target_text + " mirrors " + was + ", not " + now + "; use another target, or full := true to load it anew");
				}
				if (st[3].ToString() != b.query) {
					SyncError(b.target_text + " mirrors " + b.table + " with query '" + st[3].ToString() + "', not '" + b.query +
					          "'; use another target, or full := true to load it anew");
				}
				if (st[4].ToString() != fields_text) {
					SyncError(b.target_text + " mirrors " + b.table + " with the fields " + (st[4].ToString() == "[]" ? "all" : st[4].ToString()) +
					          ", not " + (b.fields.empty() ? "all" : fields_text) + "; use another target, or full := true to load it anew");
				}
				watermark = st[6], audit_cursor = st[7], last_reconcile = st[8];
			}
			sql.Run("UPDATE " + meta + ".sync_state SET running_since = " + started_at.ToSQLString() + ", run_id = " + Literal(out.run_id) +
			        " WHERE target = " + Literal(key));
		} else {
			placeholder = true;
			sql.Run("INSERT INTO " + meta + ".sync_state (target, instance, \"user\", \"table\", query, fields, generation, running_since, "
			        "run_id) VALUES (" + Literal(key) + ", " + Literal(instance) + ", " + Literal(user) + ", " + Literal(b.table) + ", " +
			        Literal(b.query) + ", " + Literal(fields_text) + ", 1, " + started_at.ToSQLString() + ", " + Literal(out.run_id) + ")");
		}
		sql.Run("COMMIT");
		claimed = true;
	} catch (std::exception &e) {
		try {
			sql.Run("ROLLBACK", false);
		} catch (...) {
		}
		if (dynamic_cast<InterruptException *>(&e) == nullptr && IsRaceLoss(e)) {
			SyncError("another run claimed " + b.target_text + " at the same moment; try again when it ends");
		}
		throw;
	}

	// --- the run: one transaction on the target
	try {
		sql.Run("BEGIN");
		vector<string> columns, types, dropped;
		vector<string> wanted = b.fields.empty() ? all_fields : b.fields;
		for (auto required : {"sys_updated_on", "sys_id"}) {
			if (std::find(wanted.begin(), wanted.end(), required) == wanted.end()) {
				wanted.insert(wanted.begin(), required);
			}
		}
		if (b.full) {
			sql.Run("DROP TABLE IF EXISTS " + target); // it has a state: a mirror this function manages
		}
		const bool exists = target_exists();
		std::map<string, string> have;
		if (exists) {
			// from the target's catalog only: duckdb_columns() would list every attached catalog, ServiceNow's names included
			for (auto &col : sql.TableColumns(b.target_db, b.target_schema, b.target_table)) {
				have[col.first] = col.second;
			}
		}
		for (auto &w : wanted) {
			if (!available.count(w)) {
				if (have.count(w)) { // gone from ServiceNow: the column stays, NULL from now on
					dropped.push_back(w);
					continue;
				}
				SyncError(b.table + " has no field '" + w + "'");
			}
			columns.push_back(w);
			types.push_back(available[w]);
		}
		if (b.fields.empty()) {
			for (auto &h : have) {
				if (!available.count(h.first)) {
					dropped.push_back(h.first);
				}
			}
		}
		vector<string> added;
		if (!exists) {
			string ddl;
			for (idx_t i = 0; i < columns.size(); i++) {
				ddl += (i ? ", " : "") + Quote(columns[i]) + " " + types[i];
			}
			sql.Run("CREATE TABLE " + target + " (" + ddl + ")");
		} else {
			for (idx_t i = 0; i < columns.size(); i++) {
				auto it = have.find(columns[i]);
				if (it == have.end()) {
					sql.Run("ALTER TABLE " + target + " ADD COLUMN " + Quote(columns[i]) + " " + types[i]);
					added.push_back(columns[i]);
				} else if (it->second != types[i]) {
					SyncError(b.table + "." + columns[i] + " is " + types[i] + " in ServiceNow now, " + it->second + " in " + b.target_text +
					          "; re-create the target with full := true");
				}
			}
		}
		const auto size_before = sql.One("SELECT count(*) FROM " + target).GetValue<int64_t>();
		if (size_before == 0) {
			watermark = Value(LogicalType::TIMESTAMP_TZ); // a new or emptied target is loaded in full
		}
		out.mode = watermark.IsNull() ? "full" : "incremental";

		string list;
		for (auto &c : columns) {
			list += (list.empty() ? "" : ", ") + Quote(c);
		}
		const string source = b.query.empty() ? source_table
		                                      : "servicenow_query(" + Literal(b.catalog) + ", " + Literal(b.table) + ", " +
		                                            Literal(b.query) + ")";
		const string window = watermark.IsNull() ? string() : " WHERE sys_updated_on >= " + Minus(watermark, b.overlap).ToSQLString();
		sql.Run("CREATE OR REPLACE TEMP TABLE _sn_delta AS SELECT " + list + " FROM " + source + window +
		        " QUALIFY row_number() OVER (PARTITION BY sys_id ORDER BY sys_updated_on DESC NULLS LAST) = 1");
		out.failures = sql.One("SELECT count(*) FROM servicenow_conversion_failures()").GetValue<int64_t>();
		out.rows_read = sql.One("SELECT count(*) FROM _sn_delta").GetValue<int64_t>();
		string same;
		for (auto &c : columns) {
			same += (same.empty() ? "" : " AND ") + string("d.") + Quote(c) + " IS NOT DISTINCT FROM t." + Quote(c);
		}
		auto counts = sql.Run("SELECT count(t.sys_id), count(t.sys_id) FILTER (WHERE " + same + ") FROM _sn_delta d LEFT JOIN " + target +
		                      " t ON t.sys_id = d.sys_id");
		const auto existing = counts[0][0].GetValue<int64_t>();
		out.unchanged = counts[0][1].GetValue<int64_t>();
		out.updated = existing - out.unchanged;
		out.inserted = out.rows_read - existing;

		// what to remove, all of it known before anything is removed, and guarded together
		Removals removals;
		if (out.mode == "incremental") {
			FindRemovals(sql, context, b, target, source_table, source, window, server_now, audit_cursor, last_reconcile, out,
			             removals);
		} else {
			audit_cursor = server_now; // a full load needs no deletes; the audit is read from here on
			last_reconcile = server_now;
		}
		const auto remove = static_cast<int64_t>(removals.Total());
		const int64_t limit = b.max_delete >= 0 ? b.max_delete : std::max<int64_t>((size_before * 5 + 99) / 100, 100);
		if (remove > limit) {
			SyncError("this run would remove " + std::to_string(remove) + " of " + std::to_string(size_before) + " records of " +
			          b.target_text + " (deleted in ServiceNow, outside the query now, or no longer visible to the user of secret '" +
			          creds.secret_name + "'); max_delete allows " + std::to_string(limit) +
			          ". Check the user's access, or allow it: max_delete := " + std::to_string(remove));
		}

		sql.Run("DELETE FROM " + target + " USING _sn_delta WHERE " + target + ".sys_id = _sn_delta.sys_id");
		sql.Run("INSERT INTO " + target + " BY NAME SELECT " + list + " FROM _sn_delta");
		std::set<string> gone(removals.audit.begin(), removals.audit.end());
		gone.insert(removals.compared.begin(), removals.compared.end());
		gone.insert(removals.left_query.begin(), removals.left_query.end());
		if (!gone.empty()) {
			sql.Run("DELETE FROM " + target + " WHERE sys_id IN (" + InList(vector<string>(gone.begin(), gone.end())) + ")");
		}
		out.left_query = static_cast<int64_t>(removals.left_query.size());
		out.deleted = static_cast<int64_t>(gone.size()) - out.left_query;
		for (idx_t i = 0; i < removals.restore.size(); i += 100) {
			vector<string> chunk(removals.restore.begin() + i, removals.restore.begin() + MinValue<idx_t>(i + 100, removals.restore.size()));
			sql.Run("INSERT INTO " + target + " BY NAME SELECT " + list + " FROM " + source + " WHERE sys_id IN (" + InList(chunk) + ")");
		}
		out.restored = static_cast<int64_t>(removals.restore.size());
		if (!added.empty() && out.mode == "incremental") { // every record gets the new columns, not only those updated later
			string cols = "sys_id", set;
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

		// the new watermark: the newest record read, capped by the instance's clock, never lower than before
		watermark = Greatest(watermark, Least(sql.One("SELECT max(sys_updated_on) FROM _sn_delta"), server_now));
		out.watermark = watermark;
		sql.Run("UPDATE " + meta + ".sync_state SET instance = " + Literal(instance) + ", \"user\" = " + Literal(user) + ", \"table\" = " +
		        Literal(b.table) + ", query = " + Literal(b.query) + ", fields = " + Literal(fields_text) + ", generation = " +
		        std::to_string(generation) + ", watermark = " + watermark.ToSQLString() + ", audit_cursor = " + audit_cursor.ToSQLString() +
		        ", last_reconcile = " + last_reconcile.ToSQLString() + ", running_since = NULL, run_id = NULL WHERE target = " +
		        Literal(key));
		const auto finished_at = Value::TIMESTAMPTZ(timestamp_tz_t(Timestamp::GetCurrentTimestamp()));
		sql.Run("INSERT INTO " + meta + ".sync_runs (run_id, target, started, finished, mode, committed, rows_read, inserted, updated, "
		        "unchanged, left_query, deleted, restored, deletes_by, watermark, note) VALUES (" + Literal(out.run_id) + ", " + Literal(key) +
		        ", " + started_at.ToSQLString() + ", " + finished_at.ToSQLString() + ", " + Literal(out.mode) + ", true, " +
		        std::to_string(out.rows_read) + ", " + std::to_string(out.inserted) + ", " + std::to_string(out.updated) + ", " +
		        std::to_string(out.unchanged) + ", " + std::to_string(out.left_query) + ", " + std::to_string(out.deleted) + ", " +
		        std::to_string(out.restored) + ", " + Literal(out.deletes_by) + ", " + watermark.ToSQLString() + ", " +
		        (out.note.empty() ? string("NULL") : Literal(out.note)) + ")");
		sql.Run("COMMIT");
	} catch (std::exception &e) {
		const string error = ErrorData(e).RawMessage();
		try {
			sql.Run("ROLLBACK", false);
		} catch (...) {
		}
		if (claimed) {
			try { // the target and its state stay as they were; the claim is released and the failure logged, also after Ctrl-C
				sql.Run("BEGIN", false);
				if (placeholder) {
					sql.Run("DELETE FROM " + meta + ".sync_state WHERE target = " + Literal(key) + " AND run_id = " + Literal(out.run_id), false);
				} else {
					sql.Run("UPDATE " + meta + ".sync_state SET running_since = NULL, run_id = NULL WHERE target = " + Literal(key) +
					            " AND run_id = " + Literal(out.run_id),
					        false);
				}
				const auto finished_at = Value::TIMESTAMPTZ(timestamp_tz_t(Timestamp::GetCurrentTimestamp()));
				sql.Run("INSERT INTO " + meta + ".sync_runs (run_id, target, started, finished, mode, committed, error) VALUES (" +
				            Literal(out.run_id) + ", " + Literal(key) + ", " + started_at.ToSQLString() + ", " + finished_at.ToSQLString() +
				            ", " + Literal(out.mode) + ", false, " + Literal(error) + ")",
				        false);
				sql.Run("COMMIT", false);
			} catch (...) {
			}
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
	duckdb_compat::AddNamedParameter(sync, "reconcile_every", LogicalType::INTERVAL);
	CreateTableFunctionInfo info(Named(sync, {"catalog", "table"}));
	FunctionDescription d;
	d.parameter_names = {"catalog", "table"};
	d.description = "servicenow_sync(catalog, table, target := 'db.schema.table', query, fields, deletes, overlap, full, max_delete, reconcile_every): "
	                "an incremental mirror of a ServiceNow table into a table of any attached DuckDB database. Each run reads what "
	                "changed since the last one and commits on its own; the state is kept in the target database (_servicenow).";
	d.examples = {"CALL servicenow_sync('sn', 'incident', target := 'lake.main.incident')"};
	d.categories = {"servicenow"};
	info.descriptions.push_back(std::move(d));
	loader.RegisterFunction(std::move(info));
}

} // namespace servicenow
} // namespace duckdb
