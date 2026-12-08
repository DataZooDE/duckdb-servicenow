// INSERT, UPDATE and DELETE on an attached instance (docs/design/writes.md): the sinks stage each statement, the
// transaction keeps what its statements staged, and COMMIT sends it with the Batch API.
#include "sn_write.hpp"

#include "sn_encode.hpp"
#include "sn_catalog.hpp"
#include "sn_decode.hpp"
#include "sn_error.hpp"
#include "sn_functions.hpp"
#include "sn_http.hpp"
#include "sn_pushdown.hpp"
#include "sn_result.hpp"
#include "sn_url.hpp"

#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/execution/operator/projection/physical_projection.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/operator/logical_update.hpp"
#include "duckdb/transaction/transaction.hpp"
#include "duckdb/transaction/transaction_manager.hpp"
#include "duckdb_compat.hpp"
#include "yyjson.hpp"

#include <random>
#include <map>
#include <set>
#include <unordered_map>

namespace duckdb {
namespace servicenow {

namespace {

constexpr size_t kMaxStagedBytes = size_t(256) << 20;
constexpr size_t kMaxRequestBytes = size_t(4) << 20; // one Batch API call
const char *const kNoMerge =
    "MERGE INTO and INSERT ... ON CONFLICT are not supported on ServiceNow: use UPDATE for the records that exist and INSERT for "
    "the others";

int64_t Setting(ClientContext &context, const char *name, int64_t fallback) {
	Value v;
	if (duckdb_compat::TryGetContextSetting(context, name, v) && !v.IsNull()) {
		return v.GetValue<int64_t>();
	}
	return fallback;
}

bool BoolSetting(ClientContext &context, const char *name) {
	Value v;
	return duckdb_compat::TryGetContextSetting(context, name, v) && !v.IsNull() && BooleanValue::Get(v);
}

string WithThousands(size_t n) {
	auto s = std::to_string(n);
	for (int i = static_cast<int>(s.size()) - 3; i > 0; i -= 3) {
		s.insert(static_cast<size_t>(i), ",");
	}
	return s;
}

string NewSysId() {
	static std::random_device device; // the operating system's CSPRNG
	static mutex lock;
	uint8_t bytes[16];
	lock_guard<mutex> guard(lock);
	for (size_t i = 0; i < 16; i += 4) {
		const uint32_t r = device();
		std::memcpy(bytes + i, &r, 4);
	}
	return SysIdFromBytes(bytes);
}

//! System fields the instance maintains itself, whatever the dictionary says.
bool IsSystemField(const string &name) {
	return name == "sys_created_on" || name == "sys_created_by" || name == "sys_updated_on" || name == "sys_updated_by" ||
	       name == "sys_mod_count" || name == "sys_class_name";
}

//! Whether the stored value of a field can be compared with what was sent.
Check CheckOf(const ColumnSpec &c) {
	static const std::set<string> unverifiable = {"journal",        "journal_input", "journal_list",    "html",     "translated_html",
	                                              "translated_text", "script",        "script_plain",    "password", "password2",
	                                              "conditions",      "user_input",    "translated_field"};
	switch (c.kind) {
	case SnKind::INTEGER:
	case SnKind::BIGINT:
		return Check::INTEGER;
	case SnKind::DOUBLE:
		return Check::NUMBER;
	case SnKind::LIST:
	case SnKind::CURRENCY:
		return Check::NONE;
	case SnKind::VARCHAR:
		return unverifiable.count(c.internal_type) ? Check::NONE : Check::EXACT;
	default:
		return Check::EXACT;
	}
}

// --- the transaction: what its statements staged ------------------------------------------------
class SnTransaction : public Transaction {
public:
	SnTransaction(TransactionManager &manager, ClientContext &context) : Transaction(manager, context) {
	}
	vector<Change> staged;
	size_t deletes = 0;
	size_t bytes = 0;
	bool wrote = false; // a DML statement ran, also one that matched nothing
	Credentials creds;
};

// --- the sinks ------------------------------------------------------------------------------------
enum class WriteKind { INSERT, UPDATE, DELETE };

struct WriteSinkState : public GlobalSinkState {
	vector<Change> changes;
	size_t bytes = 0;
	std::set<string> seen;
	std::unordered_map<string, string> resolved; // column + display text -> value, per statement
	std::map<string, vector<Choice>> choices; // per column: one fetch however many labels
	bool data_source_checked = false;
	idx_t count = 0;
	bool returned = false;
};

class SnWrite : public PhysicalOperator {
public:
	SnWrite(PhysicalPlan &plan, WriteKind kind_p, TableCatalogEntry &table_p, shared_ptr<WriteTarget> target_p, vector<idx_t> columns_p,
	        vector<idx_t> source_p, vector<unique_ptr<Expression>> expressions_p, idx_t row_id_p, idx_t estimated_cardinality)
	    : PhysicalOperator(plan, PhysicalOperatorType::EXTENSION, {LogicalType::BIGINT}, estimated_cardinality), kind(kind_p),
	      table(table_p), catalog(table_p.ParentCatalog()), target(std::move(target_p)), columns(std::move(columns_p)), source(std::move(source_p)),
	      expressions(std::move(expressions_p)), row_id(row_id_p) {
	}

	string GetName() const override {
		return kind == WriteKind::INSERT ? "SERVICENOW_INSERT" : kind == WriteKind::UPDATE ? "SERVICENOW_UPDATE" : "SERVICENOW_DELETE";
	}
	unique_ptr<GlobalSinkState> GetGlobalSinkState(ClientContext &) const override {
		return make_uniq<WriteSinkState>();
	}
	bool IsSink() const override {
		return true;
	}
	bool ParallelSink() const override {
		return false; // a statement's changes keep the order of its rows
	}
	bool IsSource() const override {
		return true;
	}

	SinkResultType Sink(ExecutionContext &context, DataChunk &chunk, OperatorSinkInput &input) const override {
		auto &state = input.global_state.Cast<WriteSinkState>();
		auto &client = context.client;
		DataChunk values;
		if (kind == WriteKind::UPDATE) {
			vector<LogicalType> types;
			for (auto &e : expressions) {
				types.push_back(duckdb_compat::ReturnType(*e));
			}
			values.Initialize(Allocator::Get(client), types);
			ExpressionExecutor executor(client, expressions);
			executor.Execute(chunk, values);
		}
		const auto cap = static_cast<size_t>(Setting(client, "servicenow_max_write_rows", 10000));
		auto &tx = static_cast<SnTransaction &>(Transaction::Get(client, catalog));
		for (idx_t r = 0; r < chunk.size(); r++) {
			if (tx.staged.size() + state.count >= cap) { // over the cap: only counted, for the error at the end of the statement
				state.count++;
				continue;
			}
			Change change;
			change.table = target->schema.name;
			change.route = target->route == "import_set" ? Route::IMPORT_SET : target->route == "ire" ? Route::IRE : Route::TABLE;
			change.data_source = target->data_source;
			if (kind == WriteKind::DELETE) {
				change.op = ChangeOp::DELETE;
				change.sys_id = chunk.GetValue(row_id, r).ToString();
				if (!state.seen.insert(change.sys_id).second) {
					continue; // a join matched the record twice: deleted once
				}
			} else if (kind == WriteKind::UPDATE) {
				change.op = ChangeOp::UPDATE;
				change.sys_id = chunk.GetValue(chunk.ColumnCount() - 1, r).ToString();
				if (!state.seen.insert(change.sys_id).second) {
					throw InvalidInputException("UPDATE would change %s %s twice: make the join match one row per record",
					                            target->schema.name, change.sys_id);
				}
				for (idx_t k = 0; k < columns.size(); k++) {
					Encode(client, state, target->schema.columns[columns[k]], values.GetValue(k, r), change);
				}
			} else {
				change.op = ChangeOp::INSERT;
				for (idx_t k = 0; k < columns.size(); k++) {
					auto &c = target->schema.columns[columns[k]];
					auto v = chunk.GetValue(source[k], r);
					if (c.name == "sys_id") {
						if (!v.IsNull()) {
							change.sys_id = v.ToString();
							change.own_sys_id = true;
							if (!IsSysId(change.sys_id)) {
								throw InvalidInputException("INSERT INTO %s: sys_id '%s' is not 32 lowercase hexadecimal digits; leave sys_id "
								                            "out and one is made",
								                            target->schema.name, change.sys_id);
							}
						}
						continue;
					}
					Encode(client, state, c, v, change);
				}
				if (change.sys_id.empty() && change.route == Route::TABLE) {
					change.sys_id = NewSysId();
				}
			}
			size_t bytes = 0;
			for (auto &f : change.fields) {
				bytes += f.name.size() + f.value.size() + 8;
			}
			if (bytes / 3 * 4 + 1024 > kMaxRequestBytes) { // Base64 in the batch request
				throw InvalidInputException("%s %s: the values of this record are larger than one Batch API request can carry: about 3 MB "
				                            "of values (they are sent Base64-encoded, at most 4 MB per request)",
				                            kind == WriteKind::INSERT ? "INSERT INTO" : "UPDATE", target->schema.name);
			}
			if (tx.bytes + state.bytes + bytes > kMaxStagedBytes) {
				throw InvalidInputException("This transaction would send more than 256 MB of values to ServiceNow: COMMIT it in parts");
			}
			state.bytes += bytes;
			state.changes.push_back(std::move(change));
			state.count++;
		}
		if (target->route == "ire") {
			CheckDataSource(client, state);
			if (kind == WriteKind::UPDATE) {
				ClassesOf(client, state, chunk.size());
			}
		}
		return SinkResultType::NEED_MORE_INPUT;
	}

	//! The data source must be a choice of cmdb_ci.discovery_source, else IRE refuses every item.
	void CheckDataSource(ClientContext &context, WriteSinkState &state) const {
		if (state.data_source_checked) {
			return;
		}
		SnClient client(context, target->creds);
		ResultDoc rows;
		GetRows(client, TablePath("sys_choice"),
		        {{"sysparm_query", "name=cmdb_ci^element=discovery_source^ORDERBYvalue"}, {"sysparm_fields", "value"},
		         {"sysparm_limit", "500"}},
		        rows);
		vector<string> known;
		for (auto row : rows.rows) {
			known.push_back(Text(duckdb_yyjson::yyjson_obj_get(row, "value")));
			if (known.back() == target->data_source) {
				state.data_source_checked = true;
				return;
			}
		}
		if (known.size() > 20) {
			known.resize(20);
			known.push_back("...");
		}
		throw InvalidInputException("%s %s: '%s' is not a data source of this instance (a choice of cmdb_ci.discovery_source); known: %s",
		                            kind == WriteKind::INSERT ? "INSERT INTO" : "UPDATE", target->schema.name, target->data_source,
		                            StringUtil::Join(known, ", "));
	}

	//! IRE identifies within a class: an UPDATE sends each CI's own class, not the table it was selected through.
	void ClassesOf(ClientContext &context, WriteSinkState &state, idx_t rows) const {
		const auto from = state.changes.size() >= rows ? state.changes.size() - rows : 0;
		for (idx_t start = from; start < state.changes.size(); start += 100) {
			string ids;
			std::unordered_map<string, Change *> by_id;
			for (idx_t i = start; i < state.changes.size() && i < start + 100; i++) {
				ids += (ids.empty() ? "" : ",") + state.changes[i].sys_id;
				by_id[state.changes[i].sys_id] = &state.changes[i];
			}
			SnClient client(context, target->creds);
			ResultDoc found;
			GetRows(client, TablePath(target->schema.name),
			        {{"sysparm_query", "sys_idIN" + ids}, {"sysparm_fields", "sys_id,sys_class_name"}, {"sysparm_limit", "100"}},
			        found);
			for (auto row : found.rows) {
				auto it = by_id.find(Text(duckdb_yyjson::yyjson_obj_get(row, "sys_id")));
				auto cls = Text(duckdb_yyjson::yyjson_obj_get(row, "sys_class_name"));
				if (it != by_id.end() && !cls.empty()) {
					it->second->table = cls;
				}
			}
		}
	}

	SinkFinalizeType Finalize(Pipeline &, Event &, ClientContext &context, OperatorSinkFinalizeInput &input) const override {
		auto &state = input.global_state.Cast<WriteSinkState>();
		auto &tx = static_cast<SnTransaction &>(Transaction::Get(context, catalog));
		const auto total = tx.staged.size() + state.count;
		const auto cap = static_cast<size_t>(Setting(context, "servicenow_max_write_rows", 10000));
		if (total > cap) {
			throw InvalidInputException(CapText(total, cap));
		}
		if (kind == WriteKind::DELETE) {
			const auto delete_cap = static_cast<size_t>(Setting(context, "servicenow_max_delete_rows", 1000));
			if (tx.deletes + state.changes.size() > delete_cap) {
				throw InvalidInputException(
				    "This transaction would delete %s records in ServiceNow; servicenow_max_delete_rows allows %s. Narrow the WHERE "
				    "clause, or SET servicenow_max_delete_rows = %s",
				    WithThousands(tx.deletes + state.changes.size()), WithThousands(delete_cap), std::to_string(tx.deletes + state.changes.size()));
			}
		}
		if (tx.bytes + state.bytes > kMaxStagedBytes) {
			throw InvalidInputException("This transaction would send more than 256 MB of values to ServiceNow: COMMIT it in parts");
		}
		// a statement adds its changes only when it ends well (some errors do not end a DuckDB transaction)
		tx.deletes += kind == WriteKind::DELETE ? state.changes.size() : 0;
		tx.bytes += state.bytes;
		for (auto &c : state.changes) {
			tx.staged.push_back(std::move(c));
		}
		tx.wrote = true;
		tx.creds = target->creds;
		return SinkFinalizeType::READY;
	}

	SourceResultType GetDataInternal(ExecutionContext &, DataChunk &chunk, OperatorSourceInput &) const override {
		auto &state = sink_state->Cast<WriteSinkState>();
		if (!state.returned) {
			chunk.SetCardinality(1);
			chunk.SetValue(0, 0, Value::BIGINT(static_cast<int64_t>(state.count)));
			state.returned = true;
		}
		return SourceResultType::FINISHED;
	}

private:
	static string CapText(size_t n, size_t cap) {
		return "This transaction would send " + WithThousands(n) + " changes to ServiceNow; servicenow_max_write_rows allows " +
		       WithThousands(cap) + ". Narrow the statement, or SET servicenow_max_write_rows = " + std::to_string(n);
	}

	[[noreturn]] void Refuse(const ColumnSpec &c, const string &why) const {
		throw InvalidInputException("%s %s.%s: %s", kind == WriteKind::INSERT ? "INSERT INTO" : "UPDATE", target->schema.name, c.name,
		                            why);
	}

	//! What a form shows -> what the instance stores: the sys_id of the one record with that display value, or the value of the
	//! one choice with that label. Looked up here, not by the instance (sysparm_input_display_value would apply to every field).
	string Resolve(ClientContext &context, WriteSinkState &state, const ColumnSpec &c, const string &display) const {
		const auto key = c.name + '\x1f' + StringUtil::Lower(display);
		auto hit = state.resolved.find(key);
		if (hit != state.resolved.end()) {
			return hit->second;
		}
		string value;
		if (c.kind == SnKind::CHOICE) {
			std::set<string> values;
			vector<string> labels;
			auto cached = state.choices.find(c.name);
			if (cached == state.choices.end()) {
				cached = state.choices
				             .emplace(c.name, NearestChoices(context, target->creds, target->catalog, target->schema.name,
				                                             target->schema.chain, c.name))
				             .first;
			}
			auto list = cached->second;
			std::stable_sort(list.begin(), list.end(), [](const Choice &a, const Choice &b) { // as a form lists them
				if (a.sequence.IsNull() != b.sequence.IsNull()) {
					return b.sequence.IsNull();
				}
				return !a.sequence.IsNull() && a.sequence != b.sequence ? IntegerValue::Get(a.sequence) < IntegerValue::Get(b.sequence)
				                                                        : a.value < b.value;
			});
			for (auto &choice : list) {
				if (choice.inactive) {
					continue;
				}
				if (StringUtil::Lower(choice.label) == StringUtil::Lower(display)) {
					values.insert(choice.value);
				}
				if (std::find(labels.begin(), labels.end(), choice.label) == labels.end()) {
					labels.push_back(choice.label);
				}
			}
			if (values.empty()) {
				const bool cut = labels.size() > 20;
				labels.resize(std::min<size_t>(labels.size(), 20));
				Refuse(c, "no choice of " + target->schema.name + "." + c.name + " has the label '" + display + "' (labels: " +
				              StringUtil::Join(labels, ", ") + (cut ? ", ..." : "") + "); write {'value': '...'} for a value");
			}
			if (values.size() > 1) {
				Refuse(c, "the label '" + display + "' stands for several values of " + target->schema.name + "." + c.name + " (" +
				              StringUtil::Join(vector<string>(values.begin(), values.end()), ", ") + "); write {'value': '...'}");
			}
			value = *values.begin();
		} else {
			if (display.empty()) {
				Refuse(c, "an empty display text names no record; set " + c.name + " = NULL to clear the field");
			}
			if (!SafeQueryLiteral(display)) {
				Refuse(c, "the name '" + display + "' cannot be looked up (it holds ^, @ or a line break, or is NULL or javascript:); "
				          "write {'value': '<sys_id>'}");
			}
			auto field = ShownField(context, table, c.reference);
			if (field.empty()) {
				Refuse(c, "the display field of " + c.reference + " is not known here (no read access to sys_dictionary, or a display "
				          "override); write {'value': '<sys_id>'}");
			}
			SnClient client(context, target->creds);
			ResultDoc rows;
			GetRows(client, TablePath(c.reference),
			        {{"sysparm_query", field + "=" + display}, {"sysparm_fields", "sys_id"}, {"sysparm_limit", "2"},
			         {"sysparm_no_count", "true"}},
			        rows);
			if (rows.rows.empty()) {
				Refuse(c, "no " + c.reference + " has " + field + " '" + display + "' (" + c.name + " looks up " + c.reference + "." +
				              field + "); write {'value': '<sys_id>'} to name the record");
			}
			if (rows.rows.size() > 1) {
				Refuse(c, "several " + c.reference + " records have " + field + " '" + display + "'; write {'value': '<sys_id>'} to name one");
			}
			value = Text(duckdb_yyjson::yyjson_obj_get(rows.rows[0], "sys_id"));
		}
		state.resolved[key] = value;
		return value;
	}

	//! One value as the Table API stores it.
	void Encode(ClientContext &context, WriteSinkState &state, const ColumnSpec &c, const Value &v, Change &change) const {
		WrittenField f;
		f.name = c.name;
		f.check = CheckOf(c);
		string error;
		bool ok = true;
		if (v.IsNull()) {
			change.fields.push_back(f); // "" clears the field
			return;
		}
		switch (c.kind) {
		case SnKind::BOOLEAN:
			f.value = BooleanValue::Get(v) ? "true" : "false";
			break;
		case SnKind::INTEGER:
		case SnKind::BIGINT:
			f.value = v.ToString();
			break;
		case SnKind::DOUBLE:
			ok = EncodeDouble(DoubleValue::Get(v), f.value, error);
			break;
		case SnKind::TIMESTAMP: {
			const auto micros = v.GetValueUnsafe<int64_t>();
			if (!Value::IsFinite(timestamp_t(micros))) {
				Refuse(c, "an infinite date-time is not one ServiceNow stores");
			}
			ok = EncodeGlideDateTime(micros, f.value, error);
			break;
		}
		case SnKind::DATE: {
			const auto days = v.GetValueUnsafe<int32_t>();
			if (!Value::IsFinite(date_t(days))) {
				Refuse(c, "an infinite date is not one ServiceNow stores");
			}
			ok = EncodeGlideDate(days, f.value, error);
			break;
		}
		case SnKind::TIME:
			ok = EncodeGlideTime(v.GetValueUnsafe<int64_t>(), f.value, error);
			break;
		case SnKind::INTERVAL: {
			auto i = IntervalValue::Get(v);
			ok = EncodeGlideDuration(i.months, i.days, i.micros, f.value, error);
			break;
		}
		case SnKind::CURRENCY: {
			// A-26: an amount in the instance's currency, or 'CODE;amount'. The instance stores anything else as 0 without an
			// error, so the code is checked here; it reads the value back converted, so it is not verified.
			auto &m = StructValue::GetChildren(v);
			if (m[0].IsNull()) {
				Refuse(c, "needs an amount; to clear the field, set it to NULL");
			}
			string amount = m[0].ToString();
			while (amount.find('.') != string::npos && (amount.back() == '0' || amount.back() == '.')) {
				const bool dot = amount.back() == '.';
				amount.pop_back();
				if (dot) {
					break;
				}
			}
			if (m[1].IsNull()) {
				f.value = amount;
			} else {
				const auto code = m[1].ToString();
				bool ok_code = code.size() == 3;
				for (char ch : code) {
					ok_code = ok_code && ch >= 'A' && ch <= 'Z';
				}
				if (!ok_code) {
					Refuse(c, "currency is a three-letter currency code such as 'EUR' (got '" + code +
					              "'); NULL means the instance's currency");
				}
				f.value = code + ";" + amount;
			}
			break;
		}
		case SnKind::REFERENCE:
		case SnKind::CHOICE: {
			auto &m = StructValue::GetChildren(v);
			if (!m[0].IsNull()) {
				f.value = m[0].ToString();
				if (c.kind == SnKind::REFERENCE) {
					change.points_to.push_back(f.value);
				}
			} else if (!m[1].IsNull()) {
				f.value = Resolve(context, state, c, m[1].ToString());
				if (c.kind == SnKind::REFERENCE) {
					change.points_to.push_back(f.value);
				}
			} else {
				Refuse(c, "the struct has neither value nor display (a subquery that finds no record gives NULL); check the lookup, or "
				          "set " + c.name + " = NULL to clear the field");
			}
			break;
		}
		case SnKind::LIST: {
			auto &m = StructValue::GetChildren(v);
			if (!m[0].IsNull()) {
				vector<string> elements;
				for (auto &e : ListValue::GetChildren(m[0])) {
					if (!e.IsNull()) {
						elements.push_back(e.ToString());
						change.points_to.push_back(elements.back());
					}
				}
				ok = EncodeList(elements, f.value, error);
			} else if (!m[1].IsNull() && !ListValue::GetChildren(m[1]).empty()) {
				Refuse(c, "a list is written by its sys_ids: give {'value': ['<sys_id>', ...]}");
			} else {
				Refuse(c, "the struct has neither value nor display (a subquery that finds no record gives NULL); check the lookup, or "
				          "set " + c.name + " = NULL to clear the field");
			}
			break;
		}
		default:
			f.value = v.ToString();
			break;
		}
		if (!ok) {
			Refuse(c, error);
		}
		change.fields.push_back(std::move(f));
	}

	WriteKind kind;
	TableCatalogEntry &table;
	Catalog &catalog;
	shared_ptr<WriteTarget> target;
	vector<idx_t> columns;                     // schema column per written value
	vector<idx_t> source;                      // INSERT: the child's column of each
	vector<unique_ptr<Expression>> expressions; // UPDATE: the new values
	idx_t row_id;                              // DELETE: the child's column with the row id
};

bool IsStaging(const TableSchema &schema) {
	return std::find(schema.chain.begin(), schema.chain.end(), "sys_import_set_row") != schema.chain.end();
}

//! The checks every write makes before a row is read.
void CheckWritable(const WriteTarget &t, const char *statement, bool returning) {
	if (!t.writable) {
		throw InvalidInputException(ReadOnlyText(t.catalog, t.creds.secret_name));
	}
	const string kind = statement;
	if (t.route == "import_set") {
		if (!IsStaging(t.schema)) {
			throw InvalidInputException("%s %s: WRITE_ROUTES sends it as an import set, but %s is not a staging table (it does not extend "
			                            "sys_import_set_row); write the staging table, for example INSERT INTO %s.u_imp_...",
			                            kind == "INSERT" ? "INSERT INTO" : kind, t.schema.name, t.schema.name, t.catalog);
		}
		if (kind != "INSERT") {
			throw InvalidInputException("%s %s: import set rows are only inserted; the transform map decides whether a record is created "
			                            "or updated",
			                            kind, t.schema.name);
		}
	} else if (t.route == "ire") {
		if (kind == "DELETE") {
			throw InvalidInputException("DELETE on %s: IRE does not delete; retire the CI instead: UPDATE ... SET install_status = "
			                            "{'value': '7'} (through an ATTACH without the route, if IRE should not decide)",
			                            t.schema.name);
		}
		if (kind == "INSERT" && t.schema.name == "cmdb_ci") {
			throw InvalidInputException("INSERT INTO cmdb_ci: IRE needs the class of the CI: insert into the table of that class, for "
			                            "example cmdb_ci_computer");
		}
		if (t.data_source.empty()) {
			throw InvalidInputException("%s %s: the WRITE_ROUTES entry for IRE needs a data source: {'route': 'ire', 'data_source': '<a "
			                            "choice of cmdb_ci.discovery_source>'}",
			                            kind == "INSERT" ? "INSERT INTO" : kind, t.schema.name);
		}
	}
	if (returning) {
		throw NotImplementedException("%s ... RETURNING is not supported on ServiceNow: the changes are sent at COMMIT, so their outcome "
		                              "is not known yet. Read the records after COMMIT (servicenow_last_commit() has their sys_id)",
		                              statement);
	}
}

void CheckColumn(const WriteTarget &t, const ColumnSpec &c, bool inserting, const char *statement) {
	if (t.route != "table" && c.name == "sys_id" && inserting) {
		throw InvalidInputException("%s %s: sys_id is chosen by %s; leave it out", statement, t.schema.name,
		                            t.route == "ire" ? "IRE" : "ServiceNow");
	}
	if (t.route == "import_set" && StringUtil::StartsWith(c.name, "sys_")) {
		throw InvalidInputException("%s %s: %s is read-only in ServiceNow; leave it out", statement, t.schema.name, c.name);
	}
	if (c.name == "sys_id") {
		if (!inserting) {
			throw InvalidInputException("UPDATE %s: sys_id cannot be changed", t.schema.name);
		}
		return;
	}
	if (c.read_only || IsSystemField(c.name)) {
		throw InvalidInputException("%s %s: %s is read-only in ServiceNow; leave it out%s", statement, t.schema.name, c.name,
		                            inserting ? " (name the columns you set: INSERT INTO ... (a, b) SELECT ..., or INSERT INTO "
		                                        "... BY NAME SELECT ...)"
		                                      : "");
	}
}

//! 2.0 binds a cast as a function (BoundCastExpression::IsCast); 1.5 as an expression class of its own.
template <class C>
auto IsCastOf(const Expression &e, int) -> decltype(C::IsCast(e), bool()) {
	return C::IsCast(e);
}
template <class C>
bool IsCastOf(const Expression &e, long) {
	return e.GetExpressionClass() == C::TYPE; // 1.5: ExpressionClass::BOUND_CAST
}

//! A reference, choice or list set from a plain string: DuckDB would fail on the cast to the STRUCT with its own words.
void CheckStructSource(const WriteTarget &t, const ColumnSpec &c, const Expression &e, const char *statement) {
	if ((c.kind != SnKind::REFERENCE && c.kind != SnKind::CHOICE && c.kind != SnKind::LIST) || !IsCastOf<BoundCastExpression>(e, 0)) {
		return;
	}
	bool from_text = false;
	ExpressionIterator::EnumerateChildren(e, [&](const Expression &child) {
		from_text = from_text || duckdb_compat::ReturnType(child).id() == LogicalTypeId::VARCHAR;
	});
	if (from_text) {
		const char *what = c.kind == SnKind::REFERENCE ? "a reference" : c.kind == SnKind::CHOICE ? "a choice" : "a list";
		const string example = c.kind == SnKind::REFERENCE ? "{'value': '<sys_id>'} or {'display': '<name>'}"
		                       : c.kind == SnKind::CHOICE  ? "{'value': '<value>'} or {'display': '<label>'}"
		                                                   : "{'value': ['<sys_id>', ...]}";
		throw InvalidInputException("%s %s.%s: %s: write %s", statement, t.schema.name, c.name, what, example);
	}
}

//! The expression that computes column `at` of `plan`'s output, through projections (DuckDB binds a SET value or an INSERT
//! column there; by the time the write is planned, the logical projections have handed their expressions to these).
const Expression *SourceOf(PhysicalOperator &plan, idx_t at) {
	PhysicalOperator *p = &plan;
	while (p->type == PhysicalOperatorType::PROJECTION) {
		auto &list = p->Cast<PhysicalProjection>().select_list;
		if (at >= list.size()) {
			return nullptr;
		}
		auto &e = *list[at];
		if (e.GetExpressionClass() != ExpressionClass::BOUND_REF || p->children.empty()) {
			return &e;
		}
		at = duckdb_compat::ReferenceIndex(e.Cast<BoundReferenceExpression>());
		p = &p->children[0].get();
	}
	return nullptr;
}

//! 1.5 plans INSERT ... ON CONFLICT here (2.0 turns it into MERGE INTO).
template <class T>
auto HasConflictAction(const T &op, int) -> decltype(op.action_type, bool()) {
	return op.action_type != OnConflictAction::THROW;
}
template <class T>
bool HasConflictAction(const T &, long) {
	return false;
}

// --- transactions ---------------------------------------------------------------------------------
string Cause(const std::exception &e) {
	ErrorData error(e);
	switch (error.Type()) {
	case ExceptionType::INTERRUPT:
		return "COMMIT was cancelled while ServiceNow was answering";
	case ExceptionType::IO:
	case ExceptionType::HTTP:
	case ExceptionType::CONNECTION:
		return "connection lost during flush: " + error.RawMessage();
	default:
		return "the flush failed after sending: " + error.RawMessage();
	}
}

//! Sends what the transaction staged; the outcome goes to servicenow_last_commit(). The text of COMMIT's error, or "".
string FlushStaged(ClientContext &context, SnTransaction &tx) {
	auto log = CommitLog::Get(context);
	FlushLimits limits;
	limits.batch_size = static_cast<size_t>(Setting(context, "servicenow_batch_size", 50));
	limits.max_resends = static_cast<int>(Setting(context, "servicenow_max_retries", FlushLimits().max_resends));
	limits.max_bytes = kMaxRequestBytes;
	unique_ptr<SnClient> client;
	Flush flush(std::move(tx.staged), limits, [&](const string &text) { return client ? client->Redact(text) : text; });
	string instance;
	try {
		client = make_uniq<SnClient>(context, tx.creds);
		instance = client->Instance().base;
	} catch (std::exception &e) { // nothing was sent: say so for every change, and why
		flush.NotStarted(ErrorData(e).RawMessage());
	}
	vector<size_t> batch;
	string request;
	while (client) {
		if (context.IsInterrupted()) {
			flush.Cancel();
			break;
		}
		if (!flush.Next(batch, request)) {
			break;
		}
		try {
			auto r = client->SendRaw("POST", "/api/now/v1/batch", {}, request, "application/json");
			if (r.status >= 200 && r.status < 300) {
				flush.Answered(batch, r.body);
			} else if (r.status >= 400 && r.status < 500) { // the instance refused the call: nothing in it ran
				flush.Refused(batch, r.status, FormatError(ParseError(r.status, client->Redact(r.body)), "POST", "/api/now/v1/batch"));
			} else {
				auto e = ParseError(r.status, client->Redact(r.body));
				flush.Lost(batch, "ServiceNow answered " + std::to_string(r.status) + (e.message.empty() ? "" : ": " + e.message));
			}
		} catch (std::exception &e) {
			flush.Lost(batch, Cause(e));
		}
	}
	// an INSERT or DELETE whose answer was lost: its sys_id tells whether it happened. Up to 100 per table in one request;
	// a record that is missing from the answer is what a 404 for it was (gone, or hidden from this user)
	std::map<string, vector<idx_t>> unsettled;
	for (auto i : flush.Unsettled()) {
		unsettled[flush.Changes()[i].table].push_back(i);
	}
	for (auto &group : unsettled) {
		for (size_t from = 0; from < group.second.size(); from += 100) {
			vector<idx_t> chunk(group.second.begin() + from, group.second.begin() + MinValue<size_t>(group.second.size(), from + 100));
			string ids;
			for (auto i : chunk) {
				ids += (ids.empty() ? "" : ",") + flush.Changes()[i].sys_id;
			}
			try {
				SnClient quick(context, tx.creds);
				quick.BeQuick(10);
				auto r = quick.SendRaw("GET", TablePath(group.first),
				                       {{"sysparm_query", "sys_idIN" + ids}, {"sysparm_fields", "sys_id"}, {"sysparm_limit", "100"},
				                        {"sysparm_no_count", "true"}},
				                       "", "");
				if (r.status != 200) {
					continue; // stays unknown
				}
				using namespace duckdb_yyjson; // NOLINT
				std::set<string> present;
				auto doc = yyjson_read(r.body.data(), r.body.size(), 0);
				auto result = doc ? yyjson_obj_get(yyjson_doc_get_root(doc), "result") : nullptr;
				const bool readable = result && yyjson_is_arr(result);
				if (readable) {
					size_t k, n;
					yyjson_val *row;
					yyjson_arr_foreach(result, k, n, row) {
						auto id = yyjson_obj_get(row, "sys_id");
						if (id && yyjson_is_str(id)) {
							present.insert(yyjson_get_str(id));
						}
					}
				}
				if (doc) {
					yyjson_doc_free(doc);
				}
				if (!readable) {
					continue;
				}
				for (auto i : chunk) {
					flush.ReadBack(i, present.count(flush.Changes()[i].sys_id) > 0);
				}
			} catch (std::exception &) { // stays unknown
			}
		}
	}
	{
		lock_guard<mutex> guard(log->lock);
		log->instance = instance;
		log->changes = flush.Changes();
	}
	return flush.ErrorText(BoolSetting(context, "servicenow_strict_writes"));
}

class SnTransactionManager : public TransactionManager {
public:
	explicit SnTransactionManager(AttachedDatabase &db) : TransactionManager(db) {
	}
	Transaction &StartTransaction(ClientContext &context) override {
		auto transaction = make_uniq<SnTransaction>(*this, context);
		auto &result = *transaction;
		lock_guard<mutex> guard(lock);
		transactions[result] = std::move(transaction);
		return result;
	}
	//! DuckDB counts a transaction whose commit failed as rolled back, without calling RollbackTransaction: this cleans up on
	//! every path itself, and never lets an exception out.
	ErrorData CommitTransaction(ClientContext &context, Transaction &transaction) override {
		unique_ptr<Transaction> owned = Take(transaction);
		if (!owned) {
			return ErrorData();
		}
		auto &tx = static_cast<SnTransaction &>(*owned);
		if (!tx.wrote) {
			return ErrorData();
		}
		try {
			auto text = FlushStaged(context, tx);
			return text.empty() ? ErrorData() : ErrorData(ExceptionType::IO, text);
		} catch (std::exception &e) {
			return ErrorData(e);
		}
	}
	void RollbackTransaction(Transaction &transaction) override {
		Take(transaction); // nothing was sent
	}
	void Checkpoint(ClientContext &, bool) override {
	}

private:
	unique_ptr<Transaction> Take(Transaction &transaction) {
		lock_guard<mutex> guard(lock);
		auto it = transactions.find(transaction);
		if (it == transactions.end()) {
			return nullptr;
		}
		auto owned = std::move(it->second);
		transactions.erase(it);
		return owned;
	}
	mutex lock;
	reference_map_t<Transaction, unique_ptr<Transaction>> transactions;
};

void BatchSizeInRange(ClientContext &, SetScope, Value &v) {
	if (v.IsNull() || IntegerValue::Get(v) < 1 || IntegerValue::Get(v) > 100) {
		throw InvalidInputException("servicenow_batch_size must be between 1 and 100; RESET servicenow_batch_size restores 50");
	}
}

void WriteCapIsPositive(ClientContext &, SetScope, Value &v) {
	if (v.IsNull() || BigIntValue::Get(v) < 1) {
		throw InvalidInputException("servicenow_max_write_rows must be at least 1, got %s", v.ToString());
	}
}

void DeleteCapIsPositive(ClientContext &, SetScope, Value &v) {
	if (v.IsNull() || BigIntValue::Get(v) < 1) {
		throw InvalidInputException("servicenow_max_delete_rows must be at least 1, got %s; to refuse deletes, attach without "
		                            "ALLOW_DELETE", v.ToString());
	}
}

} // namespace

string ReadOnlyText(const string &catalog, const string &secret) {
	return "'" + catalog + "' is attached read-only. To change records, attach the instance once more for writing: ATTACH '' AS " +
	       catalog + "_write (TYPE servicenow, SECRET " + secret + ", READ_ONLY false)";
}

string NoDeleteText(const string &catalog, const string &secret) {
	return "'" + catalog + "' does not allow deletes. To delete records, attach the instance once more: ATTACH '' AS " + catalog +
	       "_delete (TYPE servicenow, SECRET " + secret + ", READ_ONLY false, ALLOW_DELETE true)";
}

shared_ptr<CommitLog> CommitLog::Get(ClientContext &context) {
	return context.registered_state->GetOrCreate<CommitLog>("servicenow_commit_log");
}

namespace {

//! The binder puts a DELETE's WHERE as a filter right above the target (and USING), so it is the first operator below the DELETE
//! apart from projections. A filter deeper down belongs to a USING subquery and restricts nothing of the target.
bool HasWhere(const LogicalOperator &delete_child) {
	auto *op = &delete_child;
	while (op->type == LogicalOperatorType::LOGICAL_PROJECTION && !op->children.empty()) {
		op = op->children[0].get();
	}
	return op->type == LogicalOperatorType::LOGICAL_FILTER;
}

//! The same on the plan DuckDB builds without its optimizer (nothing folded or pushed into the scan).
bool HasWhere(PhysicalOperator &delete_child) {
	auto *op = &delete_child;
	while (op->type == PhysicalOperatorType::PROJECTION && !op->children.empty()) {
		op = &op->children[0].get();
	}
	return op->type == PhysicalOperatorType::FILTER;
}

//! PRAGMA disable_optimizer: a field of the client config on 1.5, the setting enable_optimizer on 2.0.
template <class C>
auto OptimizerOn(const C &config, ClientContext &, int) -> decltype(bool(config.enable_optimizer)) {
	return config.enable_optimizer;
}
template <class C>
bool OptimizerOn(const C &, ClientContext &context, long) {
	Value on;
	return !duckdb_compat::TryGetContextSetting(context, "enable_optimizer", on) || on.IsNull() || BooleanValue::Get(on);
}

[[noreturn]] void RefuseUnrestrictedDelete(TableCatalogEntry &table) {
	throw InvalidInputException("DELETE without WHERE would remove every %s record you can see; write WHERE true if you mean that",
	                            duckdb_compat::Str(table.name));
}

} // namespace

PhysicalOperator &PlanSnInsert(ClientContext &, PhysicalPlanGenerator &planner, LogicalInsert &op, optional_ptr<PhysicalOperator> plan,
                               TableCatalogEntry &table, shared_ptr<WriteTarget> target) {
	CheckWritable(*target, "INSERT", op.return_chunk);
	if (HasConflictAction(op, 0)) {
		throw NotImplementedException(kNoMerge);
	}
	if (!plan) {
		throw NotImplementedException("INSERT INTO %s DEFAULT VALUES is not supported on ServiceNow: name at least one column",
		                              target->schema.name);
	}
	// Only the columns the INSERT names: the instance's defaults and business rules decide the others. DuckDB 1.5 says which in
	// column_index_map, and its child gives only those. 2.0 fills the others in the child with their (NULL) defaults, which it
	// moves out of bound_defaults: an empty entry there is a column the INSERT does not name.
	vector<idx_t> columns, source;
	const auto &list = table.GetColumns();
	for (idx_t i = 0; i < list.LogicalColumnCount(); i++) {
		idx_t at = i;
		if (!op.column_index_map.empty()) {
			at = op.column_index_map[PhysicalIndex(i)];
			if (at == DConstants::INVALID_INDEX) {
				continue;
			}
		} else if (i < op.bound_defaults.size() && !op.bound_defaults[i]) {
			continue;
		}
		CheckColumn(*target, target->schema.columns[i], true, "INSERT INTO");
		if (auto expr = SourceOf(*plan, at)) {
			CheckStructSource(*target, target->schema.columns[i], *expr, "INSERT INTO");
		}
		columns.push_back(i);
		source.push_back(at);
	}
	auto &insert = planner.Make<SnWrite>(WriteKind::INSERT, table, std::move(target), std::move(columns),
	                                     std::move(source), vector<unique_ptr<Expression>>(), 0, op.estimated_cardinality);
	insert.children.push_back(*plan);
	return insert;
}

PhysicalOperator &PlanSnUpdate(ClientContext &, PhysicalPlanGenerator &planner, LogicalUpdate &op, PhysicalOperator &plan,
                               TableCatalogEntry &table, shared_ptr<WriteTarget> target) {
	CheckWritable(*target, "UPDATE", op.return_chunk);
	vector<idx_t> columns;
	for (auto &column : op.columns) {
		CheckColumn(*target, target->schema.columns[column.index], false, "UPDATE");
		columns.push_back(column.index);
	}
	for (idx_t k = 0; k < op.expressions.size() && k < columns.size(); k++) {
		auto &e = *op.expressions[k];
		CheckStructSource(*target, target->schema.columns[columns[k]], e, "UPDATE");
		if (e.GetExpressionClass() == ExpressionClass::BOUND_REF) {
			if (auto source = SourceOf(plan, duckdb_compat::ReferenceIndex(e.Cast<BoundReferenceExpression>()))) {
				CheckStructSource(*target, target->schema.columns[columns[k]], *source, "UPDATE");
			}
		}
	}
	for (auto &e : op.expressions) {
		if (e->GetExpressionType() == ExpressionType::VALUE_DEFAULT) {
			throw NotImplementedException("UPDATE ... SET x = DEFAULT is not supported on ServiceNow: set NULL to clear a field");
		}
	}
	auto &update = planner.Make<SnWrite>(WriteKind::UPDATE, table, std::move(target), std::move(columns),
	                                     vector<idx_t>(), std::move(op.expressions), 0, op.estimated_cardinality);
	update.children.push_back(plan);
	return update;
}

PhysicalOperator &PlanSnDelete(ClientContext &context, PhysicalPlanGenerator &planner, LogicalDelete &op, PhysicalOperator &plan,
                               TableCatalogEntry &table, shared_ptr<WriteTarget> target) {
	CheckWritable(*target, "DELETE", op.return_chunk);
	if (!target->allow_delete) {
		throw InvalidInputException(NoDeleteText(target->catalog, target->creds.secret_name));
	}
	// without the optimizer, the check before it did not run; the plan then still holds every filter, also WHERE true
	if (!OptimizerOn(ClientConfig::GetConfig(context), context, 0) && !HasWhere(plan)) {
		RefuseUnrestrictedDelete(table);
	}
	auto &ref = op.expressions[0]->Cast<BoundReferenceExpression>();
	auto &del = planner.Make<SnWrite>(WriteKind::DELETE, table, std::move(target), vector<idx_t>(), vector<idx_t>(),
	                                  vector<unique_ptr<Expression>>(), duckdb_compat::ReferenceIndex(ref), op.estimated_cardinality);
	del.children.push_back(plan);
	return del;
}

void CheckWritePlan(LogicalOperator &plan) {
	if (plan.type == LogicalOperatorType::LOGICAL_DELETE) {
		auto &del = plan.Cast<LogicalDelete>();
		if (del.table.ParentCatalog().GetCatalogType() == "servicenow" && !del.children.empty() && !HasWhere(*del.children[0])) {
			RefuseUnrestrictedDelete(del.table);
		}
	}
	for (auto &child : plan.children) {
		CheckWritePlan(*child);
	}
}

unique_ptr<TransactionManager> MakeSnTransactionManager(AttachedDatabase &db) {
	return make_uniq<SnTransactionManager>(db);
}

void RegisterWriteSettings(DBConfig &config) {
	config.AddExtensionOption("servicenow_batch_size",
	                          "Changes per Batch API call when COMMIT sends INSERT, UPDATE and DELETE to ServiceNow (1 to 100).",
	                          LogicalType::INTEGER, Value::INTEGER(50), BatchSizeInRange);
	config.AddExtensionOption("servicenow_max_write_rows",
	                          "At most this many changes (INSERT, UPDATE and DELETE rows) per transaction on a ServiceNow catalog.",
	                          LogicalType::BIGINT, Value::BIGINT(10000), WriteCapIsPositive);
	config.AddExtensionOption("servicenow_max_delete_rows", "At most this many records deleted per transaction on a ServiceNow catalog.",
	                          LogicalType::BIGINT, Value::BIGINT(1000), DeleteCapIsPositive);
	config.AddExtensionOption("servicenow_strict_writes",
	                          "Fail COMMIT when ServiceNow stored a written value differently than sent (a business rule, a calculated "
	                          "field or a field ACL). The changes stay applied either way; servicenow_last_commit() shows them.",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(false));
}

} // namespace servicenow
} // namespace duckdb
