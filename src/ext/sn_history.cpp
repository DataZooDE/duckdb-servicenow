// servicenow_history: the field changes of a table, read from sys_audit, for the records and fields the user may read.
// sys_audit has a read ACL of its own and ignores those of the audited records and fields: its rows are checked against the
// table (records) and the dictionary and a zero-row query (fields) before they are shown (docs/decisions.md, record history).
#include "sn_history.hpp"

#include "sn_functions.hpp"
#include "sn_internal.hpp"

#include "sn_scan.hpp"

#include "duckdb/common/error_data.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"

#include "yyjson.hpp"

#include <cctype>
#include <map>

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace servicenow {

namespace {

const char *const kHistory = "servicenow_history";
const char *const kJournalAddition = "JOURNAL FIELD ADDITION";

[[noreturn]] void HistoryError(const string &text) {
	throw InvalidInputException("%s: %s", kHistory, text);
}

struct HistoryBind : public TableFunctionData {
	string catalog, table, query;
	vector<string> fields; // empty: all
	Value since, until;
};

struct Change {
	string sys_id, field;
	Value old_value, new_value, old_display, new_display, changed_at, changed_by, seq;
};

struct FieldInfo {
	string type, reference;
	bool choices = false;
};

//! Audit rows per batch: one request, sent with ORDER BY sys_created_on and LIMIT (pushed as Top-N).
constexpr idx_t kAuditBatch = 1000;

struct HistoryState : public GlobalTableFunctionState {
	bool started = false, done = false;
	unique_ptr<Internal> sql;
	std::map<string, FieldInfo> dictionary;
	std::map<string, std::map<string, string>> labels; // field -> value -> label
	//! The batches move forward in time: rows at `cursor` that were already read are skipped by their audit sys_id.
	Value cursor;
	bool after_cursor = false; // the next batch starts after the cursor's second, which was read whole
	std::set<string> seen_at_cursor;
	vector<Change> buffer;
	idx_t offset = 0;
};

bool IsSecret(const string &type) {
	// fail closed: a field without a known type is treated as secret
	return type.empty() || type == "password" || type == "password2" || type == "encrypted_text" || type == "masked" ||
	       StringUtil::Contains(type, "encrypted") || StringUtil::Contains(type, "password");
}

//! Two times that are both set and equal (Value's == refuses NULL).
bool SameTime(const Value &a, const Value &b) {
	return !a.IsNull() && !b.IsNull() && a == b;
}

bool IsJournal(const string &type) {
	return type == "journal" || type == "journal_input" || type == "journal_list";
}

bool IsName(const string &name) {
	if (name.empty()) {
		return false;
	}
	for (auto c : name) {
		if (!(std::islower(static_cast<unsigned char>(c)) || std::isdigit(static_cast<unsigned char>(c)) || c == '_')) {
			return false;
		}
	}
	return true;
}

//! Rethrows a cancellation; anything else may be degraded by the caller.
void RethrowInterrupt(const std::exception &e) {
	if (ErrorData(e).Type() == ExceptionType::INTERRUPT) {
		throw InterruptException();
	}
}

unique_ptr<FunctionData> HistoryBindFn(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &types,
                                       duckdb_compat::BindNames &names) {
	auto bind = make_uniq<HistoryBind>();
	if (input.inputs[0].IsNull() || input.inputs[1].IsNull()) {
		HistoryError("the catalog and the table must not be NULL");
	}
	bind->catalog = input.inputs[0].ToString();
	bind->table = StringUtil::Lower(input.inputs[1].ToString());
	if (!IsName(bind->table)) {
		HistoryError("'" + bind->table + "' is not a table name");
	}
	for (auto &kv : input.named_parameters) {
		auto key = StringUtil::Lower(duckdb_compat::Str(kv.first));
		auto &v = kv.second;
		if (v.IsNull()) {
			HistoryError(key + " is NULL; leave it out to not limit by it");
		}
		if (key == "fields") {
			for (auto &f : ListValue::GetChildren(v)) {
				auto name = f.IsNull() ? string() : StringUtil::Lower(f.ToString());
				if (!IsName(name)) {
					HistoryError("'" + name + "' in fields is not a field name");
				}
				bind->fields.push_back(name);
			}
			if (bind->fields.empty()) {
				HistoryError("fields is empty; leave it out for all fields");
			}
		} else if (key == "query") {
			bind->query = v.ToString();
		} else if (key == "since") {
			bind->since = v;
		} else if (key == "until") {
			bind->until = v;
		}
	}
	auto pair = LogicalType::STRUCT({{"value", LogicalType::VARCHAR}, {"display", LogicalType::VARCHAR}});
	names = {"sys_id", "field", "old_value", "new_value", "changed_at", "changed_by", "seq"};
	types = {LogicalType::VARCHAR, LogicalType::VARCHAR, pair, pair, LogicalType::TIMESTAMP_TZ, LogicalType::VARCHAR,
	         LogicalType::INTEGER};
	return std::move(bind);
}

unique_ptr<GlobalTableFunctionState> HistoryInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<HistoryState>();
}

string NameList(const vector<string> &names) {
	string out;
	for (auto &n : names) {
		out += (out.empty() ? "" : ", ") + Literal(n);
	}
	return out;
}

string Join(const vector<string> &names, const string &sep) {
	string out;
	for (auto &n : names) {
		out += (out.empty() ? "" : sep) + n;
	}
	return out;
}

//! servicenow_request(catalog, 'GET', table path, params): status and body.
std::pair<int32_t, string> Get(Internal &sql, const HistoryBind &bind, const string &query, const string &fields,
                               idx_t limit) {
	auto rows = sql.Run("SELECT http_status, body::VARCHAR FROM servicenow_request(" + Literal(bind.catalog) + ", 'GET', " +
	                    Literal("/api/now/table/" + bind.table) + ", params := MAP {'sysparm_query': " + Literal(query) +
	                    ", 'sysparm_fields': " + Literal(fields) + ", 'sysparm_limit': " + Literal(std::to_string(limit)) +
	                    "})");
	if (rows.empty()) {
		return {0, string()};
	}
	return {rows[0][0].IsNull() ? 0 : rows[0][0].GetValue<int32_t>(), rows[0][1].IsNull() ? string() : rows[0][1].ToString()};
}

//! The named fields the user may not read: one zero-row query (a condition on such a field is refused with 403 as a whole),
//! split on 403. Only for the error a named field gets; what is shown is decided per record (Readable).
std::set<string> UnreadableNamed(Internal &sql, const HistoryBind &bind, const vector<string> &fields) {
	std::set<string> out;
	if (fields.empty()) {
		return out;
	}
	string query;
	for (auto &f : fields) {
		query += (query.empty() ? "" : "^OR") + f + "ISNOTEMPTY";
	}
	auto code = Get(sql, bind, query + "^sys_id=0", "sys_id", 1).first;
	if (code == 200) {
		return out;
	}
	if (code != 403) {
		HistoryError("could not check whether you may read " + Join(fields, ", ") + " of " + bind.table +
		             ": ServiceNow answered " + std::to_string(code));
	}
	if (fields.size() == 1) {
		out.insert(fields[0]);
		return out;
	}
	const auto half = fields.begin() + fields.size() / 2;
	for (auto &f : UnreadableNamed(sql, bind, vector<string>(fields.begin(), half))) {
		out.insert(f);
	}
	for (auto &f : UnreadableNamed(sql, bind, vector<string>(half, fields.end()))) {
		out.insert(f);
	}
	return out;
}

//! For each record the user may read, the fields among `fields` the instance returns for it: a field the user may not read
//! (also by a rule that depends on the record) is left out of the answer. Records missing from the answer are not readable.
std::map<string, std::set<string>> Readable(Internal &sql, const HistoryBind &bind, const vector<string> &ids,
                                            const vector<string> &fields) {
	std::map<string, std::set<string>> out;
	const string list = "sys_id," + Join(fields, ",");
	// the ids and the field list share a URL: fewer ids per request when the list is long
	const idx_t budget = kMaxQueryBytes > list.size() + 200 ? kMaxQueryBytes - list.size() - 200 : 0;
	const idx_t step = MaxValue<idx_t>(1, MinValue<idx_t>(100, budget / 33));
	for (idx_t i = 0; i < ids.size(); i += step) {
		vector<string> chunk(ids.begin() + i, ids.begin() + MinValue<idx_t>(ids.size(), i + step));
		auto answer = Get(sql, bind, "sys_idIN" + Join(chunk, ","), list, chunk.size());
		if (answer.first != 200) {
			HistoryError("could not check which changes of " + bind.table + " you may read: ServiceNow answered " +
			             std::to_string(answer.first));
		}
		auto doc = yyjson_read(answer.second.data(), answer.second.size(), 0);
		auto result = doc ? yyjson_obj_get(yyjson_doc_get_root(doc), "result") : nullptr;
		if (!result || !yyjson_is_arr(result)) {
			if (doc) {
				yyjson_doc_free(doc);
			}
			HistoryError("could not check which changes of " + bind.table + " you may read: the answer holds no records");
		}
		size_t idx, max;
		yyjson_val *record;
		yyjson_arr_foreach(result, idx, max, record) {
			auto id = yyjson_obj_get(record, "sys_id");
			if (!yyjson_is_obj(record) || !id || !yyjson_is_str(id)) {
				continue;
			}
			auto &keys = out[yyjson_get_str(id)];
			size_t kidx, kmax;
			yyjson_val *key, *value;
			yyjson_obj_foreach(record, kidx, kmax, key, value) {
				keys.insert(yyjson_get_str(key));
			}
		}
		yyjson_doc_free(doc);
	}
	return out;
}

std::map<string, string> ChoiceLabels(Internal &sql, const HistoryBind &bind, const string &field) {
	std::map<string, string> out;
	try {
		auto rows = sql.Run("SELECT value, label FROM servicenow_choices(" + Literal(bind.catalog) + ", " +
		                    Literal(bind.table) + ", " + Literal(field) + ") ORDER BY language = 'en' DESC, inactive, sequence");
		for (auto &r : rows) {
			if (!r[0].IsNull() && !r[1].IsNull() && !out.count(r[0].ToString())) {
				out[r[0].ToString()] = r[1].ToString();
			}
		}
	} catch (std::exception &e) {
		RethrowInterrupt(e); // without the right to read sys_choice, the stored codes are shown
	}
	return out;
}

//! sys_id -> display value of the referenced records the user may read; others, or a table the user may not read, have none.
std::map<string, string> ReferenceDisplays(Internal &sql, const HistoryBind &bind, const string &table,
                                           const std::set<string> &ids) {
	std::map<string, string> out;
	if (ids.empty() || !IsName(table)) {
		return out;
	}
	try {
		auto display = sql.One("SELECT column_name FROM servicenow_describe(" + Literal(bind.catalog) + ", " + Literal(table) +
		                       ") WHERE display LIMIT 1");
		if (display.IsNull()) {
			return out;
		}
		auto column = Quote(display.ToString());
		auto type = sql.One("SELECT typeof(" + column + ") FROM " + Quote(bind.catalog) + "." + Quote(table) + " LIMIT 0");
		vector<string> all(ids.begin(), ids.end());
		for (size_t i = 0; i < all.size(); i += 100) {
			vector<string> chunk(all.begin() + i, all.begin() + MinValue<size_t>(all.size(), i + 100));
			auto rows = sql.Run("SELECT sys_id, CASE WHEN typeof(" + column + ") LIKE 'STRUCT%' THEN " + column +
			                    "['display']::VARCHAR ELSE " + column + "::VARCHAR END FROM " + Quote(bind.catalog) + "." +
			                    Quote(table) + " WHERE sys_id IN (" + InList(chunk) + ")");
			for (auto &r : rows) {
				if (!r[1].IsNull()) {
					out[r[0].ToString()] = r[1].ToString();
				}
			}
		}
	} catch (std::exception &e) {
		RethrowInterrupt(e); // a referenced table the user may not read: no display values
	}
	return out;
}

void Start(ClientContext &context, const HistoryBind &bind, HistoryState &state) {
	state.sql = make_uniq<Internal>(context);
	auto &sql = *state.sql;
	// the bounds of every request below must reach the instance, whatever the caller set: results are the same either way
	sql.Run("SET servicenow_pushdown = true");
	for (auto &r : sql.Run("SELECT column_name, internal_type, reference, has_choices FROM servicenow_describe(" +
	                       Literal(bind.catalog) + ", " + Literal(bind.table) + ")")) {
		FieldInfo info;
		info.type = r[1].IsNull() ? string() : r[1].ToString();
		info.reference = r[2].IsNull() ? string() : r[2].ToString();
		info.choices = !r[3].IsNull() && r[3].GetValue<bool>();
		state.dictionary[r[0].ToString()] = info;
	}
	for (auto &f : bind.fields) {
		auto it = state.dictionary.find(f);
		if (it == state.dictionary.end()) {
			HistoryError(bind.table + " has no field " + f);
		}
		if (IsSecret(it->second.type)) {
			HistoryError(f + " of " + bind.table + " is a password field; its changes are never shown");
		}
	}
	// checked before the audit is read: the answer must not depend on what the audit holds
	auto unreadable = UnreadableNamed(sql, bind, bind.fields);
	if (!unreadable.empty()) {
		HistoryError("you may not read " + Join(vector<string>(unreadable.begin(), unreadable.end()), ", ") + " of " +
		             bind.table + "; leave it out of fields");
	}
	if (!bind.query.empty()) {
		try {
			sql.Run("DESCRIBE SELECT sys_id FROM servicenow_query(" + Literal(bind.catalog) + ", " + Literal(bind.table) + ", " +
			        Literal(bind.query) + ")");
		} catch (std::exception &e) {
			RethrowInterrupt(e);
			auto text = ErrorData(e).RawMessage();
			text = StringUtil::Replace(text, "servicenow_query: ", "");
			text = StringUtil::Replace(text, "encoded_query", "query");
			auto line = text.find("\n\nLINE ");
			if (line != string::npos) {
				text = text.substr(0, line); // the position in the internal statement means nothing to the caller
			}
			HistoryError("query: " + text);
		}
	}
	if (!bind.since.IsNull()) {
		state.cursor = bind.since.DefaultCastAs(LogicalType::TIMESTAMP_TZ);
	}
}

//! The next batch of audit rows, checked and with display values, into state.buffer. Sets state.done after the last.
void NextBatch(const HistoryBind &bind, HistoryState &state) {
	auto &sql = *state.sql;
	// record_checkpoint >= 0 leaves out deletes (-1); unlike fieldname <> 'DELETED' it is sent, so ORDER BY ... LIMIT is too
	string where = "tablename = " + Literal(bind.table) + " AND record_checkpoint >= 0";
	if (!bind.fields.empty()) {
		where += " AND fieldname IN (" + NameList(bind.fields) + ")";
	}
	if (!bind.until.IsNull()) {
		where += " AND sys_created_on < " + bind.until.DefaultCastAs(LogicalType::TIMESTAMP_TZ).ToSQLString();
	}
	const string select = "SELECT sys_id, documentkey, fieldname, oldvalue, newvalue, sys_created_on, \"user\", "
	                      "record_checkpoint FROM " +
	                      Quote(bind.catalog) + ".sys_audit WHERE " + where;
	const string from = state.cursor.IsNull() ? string()
	                                          : string(state.after_cursor ? " AND sys_created_on > " : " AND sys_created_on >= ") +
	                                                state.cursor.ToSQLString();
	Internal::Rows audit;
	bool whole_second = false;
	try {
		audit = sql.Run(select + from + " ORDER BY sys_created_on LIMIT " + std::to_string(kAuditBatch));
		if (audit.size() == kAuditBatch && SameTime(audit.front()[5], audit.back()[5])) {
			// a batch full of one second: read that second whole, then go on after it
			audit = sql.Run(select + " AND sys_created_on = " + audit.front()[5].ToSQLString());
			whole_second = true;
		}
	} catch (std::exception &e) {
		RethrowInterrupt(e);
		auto text = ErrorData(e).RawMessage();
		if (StringUtil::Contains(text, " 403 ") && StringUtil::Contains(text, "sys_audit")) {
			HistoryError("you may not read sys_audit, where ServiceNow keeps the changes; ask for read access to it (for "
			             "example the role audit_viewer)");
		}
		throw;
	}
	// rows already returned at the cursor's second are skipped
	Internal::Rows rows;
	for (auto &r : audit) {
		if (!(!state.after_cursor && SameTime(r[5], state.cursor) && state.seen_at_cursor.count(r[0].ToString()))) {
			rows.push_back(r);
		}
	}
	if (whole_second) {
		state.cursor = audit.front()[5];
		state.after_cursor = true;
		state.seen_at_cursor.clear();
	} else if (audit.size() < kAuditBatch) {
		state.done = true;
	}
	if (!whole_second && !audit.empty()) {
		state.after_cursor = false;
		auto last = audit.back()[5];
		if (!SameTime(last, state.cursor)) {
			state.seen_at_cursor.clear();
		}
		for (auto &r : audit) {
			if (SameTime(r[5], last)) {
				state.seen_at_cursor.insert(r[0].ToString());
			}
		}
		state.cursor = last;
	}
	if (rows.empty()) {
		return;
	}

	// the fields worth checking: in the dictionary and not secret
	vector<string> ids, fields;
	std::set<string> id_set, field_set;
	for (auto &r : rows) {
		auto field = r[2].ToString();
		auto it = state.dictionary.find(field);
		if (it == state.dictionary.end() || IsSecret(it->second.type)) {
			continue;
		}
		if (id_set.insert(r[1].ToString()).second) {
			ids.push_back(r[1].ToString());
		}
		if (field_set.insert(field).second) {
			fields.push_back(field);
		}
	}
	if (ids.empty()) {
		return;
	}
	// the records that match query; then, per record, the fields the instance returns to this user
	if (!bind.query.empty()) {
		const string source = "servicenow_query(" + Literal(bind.catalog) + ", " + Literal(bind.table) + ", " +
		                      Literal(bind.query) + ")";
		auto matching = Present(sql, source, ids, bind.query);
		vector<string> kept;
		for (auto &id : ids) {
			if (matching.count(id)) {
				kept.push_back(id);
			}
		}
		ids.swap(kept);
	}
	auto readable = ids.empty() ? std::map<string, std::set<string>>() : Readable(sql, bind, ids, fields);

	vector<Change> out;
	std::map<string, std::set<string>> referenced;
	for (auto &r : rows) {
		auto id = r[1].ToString();
		auto field = r[2].ToString();
		auto it = state.dictionary.find(field);
		auto rec = readable.find(id);
		if (it == state.dictionary.end() || IsSecret(it->second.type) || rec == readable.end() || !rec->second.count(field)) {
			continue;
		}
		Change c;
		c.sys_id = id;
		c.field = field;
		c.old_value = r[3].IsNull() || r[3].ToString().empty() ? Value() : Value(r[3].ToString());
		c.new_value = r[4].IsNull() || r[4].ToString().empty() ? Value() : Value(r[4].ToString());
		c.changed_at = r[5];
		c.changed_by = r[6];
		c.seq = r[7].IsNull() ? Value(LogicalType::INTEGER) : r[7].DefaultCastAs(LogicalType::INTEGER);
		auto &type = it->second.type;
		if (IsJournal(type) && !c.old_value.IsNull() && c.old_value.ToString() == kJournalAddition) {
			c.old_value = Value();
		}
		if (type == "boolean") {
			for (auto *v : {&c.old_value, &c.new_value}) {
				if (!v->IsNull()) {
					auto s = v->ToString();
					*v = s == "1" || s == "true" ? Value("true") : s == "0" || s == "false" ? Value("false") : Value();
				}
			}
		}
		if (type == "reference" && !it->second.reference.empty()) {
			for (auto *v : {&c.old_value, &c.new_value}) {
				if (!v->IsNull()) {
					referenced[it->second.reference].insert(v->ToString());
				}
			}
		}
		out.push_back(std::move(c));
	}
	std::map<string, std::map<string, string>> displays;
	for (auto &kv : referenced) {
		displays[kv.first] = ReferenceDisplays(sql, bind, kv.first, kv.second);
	}
	for (auto &c : out) {
		auto &info = state.dictionary[c.field];
		for (auto pair : {std::make_pair(&c.old_value, &c.old_display), std::make_pair(&c.new_value, &c.new_display)}) {
			if (pair.first->IsNull()) {
				continue;
			}
			auto v = pair.first->ToString();
			if (info.type == "reference") {
				auto &d = displays[info.reference];
				*pair.second = d.count(v) ? Value(d[v]) : Value();
			} else if (info.choices) {
				if (!state.labels.count(c.field)) {
					state.labels[c.field] = ChoiceLabels(sql, bind, c.field);
				}
				auto &l = state.labels[c.field];
				*pair.second = l.count(v) ? Value(l[v]) : Value(v);
			} else {
				*pair.second = Value(v);
			}
		}
	}
	std::stable_sort(out.begin(), out.end(), [](const Change &a, const Change &b) {
		auto ta = a.changed_at.IsNull() ? string() : a.changed_at.ToString();
		auto tb = b.changed_at.IsNull() ? string() : b.changed_at.ToString();
		if (ta != tb) {
			return ta < tb;
		}
		if (a.sys_id != b.sys_id) {
			return a.sys_id < b.sys_id;
		}
		auto sa = a.seq.IsNull() ? -1 : a.seq.GetValue<int32_t>();
		auto sb = b.seq.IsNull() ? -1 : b.seq.GetValue<int32_t>();
		if (sa != sb) {
			return sa < sb;
		}
		return a.field < b.field;
	});
	state.buffer = std::move(out);
	state.offset = 0;
}

void HistoryScan(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &bind = input.bind_data->Cast<HistoryBind>();
	auto &state = input.global_state->Cast<HistoryState>();
	if (!state.started) {
		Start(context, bind, state);
		state.started = true;
	}
	while (state.offset >= state.buffer.size() && !state.done) {
		state.buffer.clear();
		state.offset = 0;
		NextBatch(bind, state);
	}
	idx_t n = 0;
	for (; state.offset < state.buffer.size() && n < STANDARD_VECTOR_SIZE; state.offset++, n++) {
		auto &c = state.buffer[state.offset];
		auto pair = [](const Value &v, const Value &d) {
			return Value::STRUCT({{"value", v.IsNull() ? Value(LogicalType::VARCHAR) : v},
			                      {"display", d.IsNull() ? Value(LogicalType::VARCHAR) : d}});
		};
		output.SetValue(0, n, Value(c.sys_id));
		output.SetValue(1, n, Value(c.field));
		output.SetValue(2, n, pair(c.old_value, c.old_display));
		output.SetValue(3, n, pair(c.new_value, c.new_display));
		output.SetValue(4, n, c.changed_at.IsNull() ? Value(LogicalType::TIMESTAMP_TZ)
		                                            : c.changed_at.DefaultCastAs(LogicalType::TIMESTAMP_TZ));
		output.SetValue(5, n, c.changed_by.IsNull() ? Value(LogicalType::VARCHAR) : Value(c.changed_by.ToString()));
		output.SetValue(6, n, c.seq);
	}
	duckdb_compat::SetChildCardinality(output, n);
}

} // namespace

void RegisterHistory(ExtensionLoader &loader) {
	TableFunction history(kHistory, {LogicalType::VARCHAR, LogicalType::VARCHAR}, HistoryScan, HistoryBindFn, HistoryInit);
	duckdb_compat::AddNamedParameter(history, "fields", LogicalType::LIST(LogicalType::VARCHAR));
	duckdb_compat::AddNamedParameter(history, "query", LogicalType::VARCHAR);
	duckdb_compat::AddNamedParameter(history, "since", LogicalType::TIMESTAMP_TZ);
	duckdb_compat::AddNamedParameter(history, "until", LogicalType::TIMESTAMP_TZ);
	CreateTableFunctionInfo info(Named(history, {"catalog", "table"}));
	FunctionDescription d;
	d.parameter_names = {"catalog", "table"};
	d.description = "servicenow_history(catalog, table, fields, query, since, until): the field changes of a table's records from "
	                "sys_audit, one row per changed field, only for records and fields you may read on the table.";
	d.examples = {"SELECT * FROM servicenow_history('sn', 'incident', fields := ['state'], since := now() - INTERVAL 7 DAY)"};
	d.categories = {"servicenow"};
	info.descriptions.push_back(std::move(d));
	loader.RegisterFunction(std::move(info));
}

} // namespace servicenow
} // namespace duckdb
