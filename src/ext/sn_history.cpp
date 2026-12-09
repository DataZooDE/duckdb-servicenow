// servicenow_history: the field changes of a table, read from sys_audit, for the records and fields the user may read.
// sys_audit has a read ACL of its own and ignores those of the audited records and fields: its rows are checked against the
// table (records) and the dictionary and a zero-row query (fields) before they are shown (docs/decisions.md, record history).
#include "sn_history.hpp"

#include "sn_functions.hpp"
#include "sn_internal.hpp"

#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"

#include <map>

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

struct HistoryState : public GlobalTableFunctionState {
	bool loaded = false;
	vector<Change> rows;
	idx_t offset = 0;
};

struct FieldInfo {
	string type, reference;
	bool choices = false;
};

bool IsSecret(const string &type) {
	return type == "password" || type == "password2" || type == "encrypted_text" || type == "masked";
}

bool IsJournal(const string &type) {
	return type == "journal" || type == "journal_input" || type == "journal_list";
}

unique_ptr<FunctionData> HistoryBindFn(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &types,
                                       duckdb_compat::BindNames &names) {
	auto bind = make_uniq<HistoryBind>();
	if (input.inputs[0].IsNull() || input.inputs[1].IsNull()) {
		HistoryError("the catalog and the table must not be NULL");
	}
	bind->catalog = input.inputs[0].ToString();
	bind->table = StringUtil::Lower(input.inputs[1].ToString());
	for (auto &kv : input.named_parameters) {
		auto key = StringUtil::Lower(duckdb_compat::Str(kv.first));
		auto &v = kv.second;
		if (v.IsNull()) {
			continue;
		}
		if (key == "fields") {
			for (auto &f : ListValue::GetChildren(v)) {
				if (!f.IsNull()) {
					bind->fields.push_back(StringUtil::Lower(f.ToString()));
				}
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

//! A list of field names as SQL.
string NameList(const vector<string> &names) {
	string out;
	for (auto &n : names) {
		out += (out.empty() ? "" : ", ") + Literal(n);
	}
	return out;
}

//! The fields among `fields` the user may not read. One zero-row query names them all (a condition on a field the user may not
//! read is refused with 403 as a whole); on a 403 the list is split until each unreadable field is found. Anything but 200 or
//! 403 is an error: a field counts as readable only on a clean answer.
std::set<string> Unreadable(Internal &sql, const HistoryBind &bind, const vector<string> &fields) {
	std::set<string> out;
	if (fields.empty()) {
		return out;
	}
	string query;
	for (auto &f : fields) {
		query += (query.empty() ? "" : "^OR") + f + "ISNOTEMPTY";
	}
	query += "^sys_id=0";
	auto status = sql.One("SELECT http_status FROM servicenow_request(" + Literal(bind.catalog) + ", 'GET', " +
	                      Literal("/api/now/table/" + bind.table) + ", params := MAP {'sysparm_query': " + Literal(query) +
	                      ", 'sysparm_limit': '1', 'sysparm_fields': 'sys_id'})");
	const auto code = status.IsNull() ? 0 : status.GetValue<int32_t>();
	if (code == 200) {
		return out;
	}
	if (code != 403) {
		HistoryError("could not check which fields of " + bind.table + " you may read: ServiceNow answered " +
		             std::to_string(code));
	}
	if (fields.size() == 1) {
		out.insert(fields[0]);
		return out;
	}
	const auto half = fields.begin() + fields.size() / 2;
	for (auto &f : Unreadable(sql, bind, vector<string>(fields.begin(), half))) {
		out.insert(f);
	}
	for (auto &f : Unreadable(sql, bind, vector<string>(half, fields.end()))) {
		out.insert(f);
	}
	return out;
}

//! value -> label of a choice field, preferring English where a value has labels in several languages.
std::map<string, string> ChoiceLabels(Internal &sql, const HistoryBind &bind, const string &field) {
	std::map<string, string> out;
	auto rows = sql.Run("SELECT value, label FROM servicenow_choices(" + Literal(bind.catalog) + ", " + Literal(bind.table) +
	                    ", " + Literal(field) + ") ORDER BY language = 'en' DESC, inactive, sequence");
	for (auto &r : rows) {
		if (!r[0].IsNull() && !r[1].IsNull() && !out.count(r[0].ToString())) {
			out[r[0].ToString()] = r[1].ToString();
		}
	}
	return out;
}

//! sys_id -> display value of the referenced records the user may read (others stay without a display value).
std::map<string, string> ReferenceDisplays(Internal &sql, const HistoryBind &bind, const string &table,
                                           const std::set<string> &ids) {
	std::map<string, string> out;
	if (ids.empty()) {
		return out;
	}
	Value display;
	try {
		display = sql.One("SELECT column_name FROM servicenow_describe(" + Literal(bind.catalog) + ", " + Literal(table) +
		                  ") WHERE display LIMIT 1");
	} catch (std::exception &) {
		return out; // a table the user may not read: no display values
	}
	if (display.IsNull()) {
		return out;
	}
	vector<string> all(ids.begin(), ids.end());
	for (size_t i = 0; i < all.size(); i += 100) {
		vector<string> chunk(all.begin() + i, all.begin() + MinValue<size_t>(all.size(), i + 100));
		auto rows = sql.Run("SELECT sys_id, " + Quote(display.ToString()) + "::VARCHAR FROM " + Quote(bind.catalog) + "." +
		                    Quote(table) + " WHERE sys_id IN (" + InList(chunk) + ")");
		for (auto &r : rows) {
			if (!r[1].IsNull()) {
				out[r[0].ToString()] = r[1].ToString();
			}
		}
	}
	return out;
}

vector<Change> Load(ClientContext &context, const HistoryBind &bind) {
	Internal sql(context);
	std::map<string, FieldInfo> dictionary;
	for (auto &r : sql.Run("SELECT column_name, internal_type, reference, has_choices FROM servicenow_describe(" +
	                       Literal(bind.catalog) + ", " + Literal(bind.table) + ")")) {
		FieldInfo info;
		info.type = r[1].IsNull() ? string() : r[1].ToString();
		info.reference = r[2].IsNull() ? string() : r[2].ToString();
		info.choices = !r[3].IsNull() && r[3].GetValue<bool>();
		dictionary[r[0].ToString()] = info;
	}
	for (auto &f : bind.fields) {
		auto it = dictionary.find(f);
		if (it == dictionary.end()) {
			HistoryError(bind.table + " has no field " + f);
		}
		if (IsSecret(it->second.type)) {
			HistoryError(f + " of " + bind.table + " is a password field; its changes are never shown");
		}
	}

	// 1. the audit rows, filtered on the instance
	string where = "tablename = " + Literal(bind.table) + " AND fieldname <> 'DELETED'";
	if (!bind.fields.empty()) {
		where += " AND fieldname IN (" + NameList(bind.fields) + ")";
	}
	if (!bind.since.IsNull()) {
		where += " AND sys_created_on >= " + bind.since.DefaultCastAs(LogicalType::TIMESTAMP_TZ).ToSQLString();
	}
	if (!bind.until.IsNull()) {
		where += " AND sys_created_on < " + bind.until.DefaultCastAs(LogicalType::TIMESTAMP_TZ).ToSQLString();
	}
	auto audit = sql.Run("SELECT documentkey, fieldname, oldvalue, newvalue, sys_created_on, \"user\", record_checkpoint FROM " +
	                     Quote(bind.catalog) + ".sys_audit WHERE " + where);

	// 2. the fields: in the dictionary, not secret, and readable by the user
	std::set<string> seen;
	vector<string> candidates;
	for (auto &r : audit) {
		auto field = r[1].ToString();
		auto it = dictionary.find(field);
		if (it == dictionary.end() || IsSecret(it->second.type) || !seen.insert(field).second) {
			continue;
		}
		candidates.push_back(field);
	}
	auto unreadable = Unreadable(sql, bind, candidates);
	for (auto &f : bind.fields) {
		if (unreadable.count(f)) {
			HistoryError("you may not read the field " + f + " of " + bind.table +
			             ", so its changes are not shown (sys_audit would show them). Leave it out of fields");
		}
	}

	// 3. the records: those the user may read on the table (and that match query), which also drops deleted ones
	vector<string> ids;
	std::set<string> distinct;
	for (auto &r : audit) {
		auto id = r[0].ToString();
		if (distinct.insert(id).second) {
			ids.push_back(id);
		}
	}
	const string from = bind.query.empty() ? Quote(bind.catalog) + "." + Quote(bind.table)
	                                       : "servicenow_query(" + Literal(bind.catalog) + ", " + Literal(bind.table) + ", " +
	                                             Literal(bind.query) + ")";
	auto visible = ids.empty() ? std::set<string>() : Present(sql, from, ids, bind.query);

	// 4. the rows, with display values
	vector<Change> out;
	std::map<string, std::set<string>> referenced; // table -> sys_ids
	for (auto &r : audit) {
		auto field = r[1].ToString();
		auto it = dictionary.find(field);
		if (it == dictionary.end() || IsSecret(it->second.type) || unreadable.count(field) || !visible.count(r[0].ToString())) {
			continue;
		}
		Change c;
		c.sys_id = r[0].ToString();
		c.field = field;
		c.old_value = r[2].IsNull() || r[2].ToString().empty() ? Value() : Value(r[2].ToString());
		c.new_value = r[3].IsNull() || r[3].ToString().empty() ? Value() : Value(r[3].ToString());
		c.changed_at = r[4];
		c.changed_by = r[5];
		c.seq = r[6].IsNull() ? Value(LogicalType::INTEGER) : r[6].DefaultCastAs(LogicalType::INTEGER);
		auto &type = it->second.type;
		if (IsJournal(type) && !c.old_value.IsNull() && c.old_value.ToString() == kJournalAddition) {
			c.old_value = Value();
		}
		if (type == "boolean") {
			for (auto *v : {&c.old_value, &c.new_value}) {
				if (!v->IsNull()) {
					auto s = v->ToString();
					*v = Value(s == "1" || s == "true" ? "true" : "false");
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
	std::map<string, std::map<string, string>> labels, displays;
	for (auto &kv : referenced) {
		displays[kv.first] = ReferenceDisplays(sql, bind, kv.first, kv.second);
	}
	for (auto &c : out) {
		auto &info = dictionary[c.field];
		for (auto pair : {std::make_pair(&c.old_value, &c.old_display), std::make_pair(&c.new_value, &c.new_display)}) {
			if (pair.first->IsNull()) {
				continue;
			}
			auto v = pair.first->ToString();
			if (info.type == "reference") {
				auto &d = displays[info.reference];
				*pair.second = d.count(v) ? Value(d[v]) : Value();
			} else if (info.choices) {
				if (!labels.count(c.field)) {
					labels[c.field] = ChoiceLabels(sql, bind, c.field);
				}
				auto &l = labels[c.field];
				*pair.second = l.count(v) ? Value(l[v]) : Value(v);
			} else {
				*pair.second = Value(v);
			}
		}
	}
	std::sort(out.begin(), out.end(), [](const Change &a, const Change &b) {
		auto ta = a.changed_at.IsNull() ? string() : a.changed_at.ToString();
		auto tb = b.changed_at.IsNull() ? string() : b.changed_at.ToString();
		if (ta != tb) {
			return ta < tb;
		}
		if (a.sys_id != b.sys_id) {
			return a.sys_id < b.sys_id;
		}
		return a.field < b.field;
	});
	return out;
}

void HistoryScan(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &bind = input.bind_data->Cast<HistoryBind>();
	auto &state = input.global_state->Cast<HistoryState>();
	if (!state.loaded) {
		state.rows = Load(context, bind);
		state.loaded = true;
	}
	idx_t n = 0;
	for (; state.offset < state.rows.size() && n < STANDARD_VECTOR_SIZE; state.offset++, n++) {
		auto &c = state.rows[state.offset];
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
