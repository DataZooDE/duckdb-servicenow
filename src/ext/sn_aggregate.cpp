#include "sn_aggregate.hpp"
#include "sn_catalog.hpp"
#include "sn_decode.hpp"
#include "sn_fields.hpp"
#include "sn_functions.hpp"
#include "sn_http.hpp"
#include "sn_meta.hpp"
#include "sn_result.hpp"
#include "sn_url.hpp"

#include "duckdb/common/types/interval.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb_compat.hpp"
#include "yyjson.hpp"

#include <algorithm>
#include <map>

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace servicenow {

namespace {

const char *const kName = "servicenow_aggregate";
const char *const kApi = "ServiceNow's Aggregate API";

const char *KindName(StatsKind kind) {
	switch (kind) {
	case StatsKind::GROUP:
		return "group_by";
	case StatsKind::COUNT:
		return "count";
	case StatsKind::SUM:
		return "sum";
	case StatsKind::AVG:
		return "avg";
	case StatsKind::MIN:
		return "min";
	default:
		return "max";
	}
}

struct StatsState : public GlobalTableFunctionState {
	ResultDoc doc;
	idx_t pos = 0;
	vector<column_t> cols;
};

//! An aggregated cell. Sums and averages have another type than the field.
Value DecodeStat(const StatsColumn &c, const string &raw, bool &failed) {
	failed = false;
	if (raw.empty()) {
		return Value(c.type);
	}
	int64_t seconds;
	if (c.type.id() == LogicalTypeId::INTERVAL) {
		failed = !ParseStatsDuration(raw, seconds) && !ParseGlideDuration(raw, seconds);
		return failed ? Value(c.type) : Value::INTERVAL(0, static_cast<int32_t>(seconds / 86400), (seconds % 86400) * Interval::MICROS_PER_SEC);
	}
	if (c.type.IsNumeric()) {
		try {
			return Value(raw).DefaultCastAs(c.type);
		} catch (std::exception &) {
			failed = true;
			return Value(c.type);
		}
	}
	return Decode(c.field, raw, nullptr, "", failed);
}

Value Cell(const StatsBind &bind, const StatsColumn &c, yyjson_val *row) {
	string raw, display;
	bool failed = false;
	Value value;
	const string what = (c.kind == StatsKind::GROUP ? "group " : KindName(c.kind)) + (c.kind == StatsKind::COUNT ? string() : c.kind == StatsKind::GROUP ? c.field.name : " of " + c.field.name) + " for " + bind.table;
	if (c.kind == StatsKind::GROUP) { // in any order
		size_t i, max;
		yyjson_val *group;
		bool found = false;
		yyjson_arr_foreach(yyjson_obj_get(row, "groupby_fields"), i, max, group) {
			if (Text(yyjson_obj_get(group, "field")) == c.field.name) {
				raw = Text(yyjson_obj_get(group, "value"));
				display = Text(yyjson_obj_get(group, "display_value"));
				found = true;
			}
		}
		if (!found) {
			throw IOException(kApi + string(" did not return the group field ") + c.field.name + " of " + bind.table);
		}
		value = c.type.id() == LogicalTypeId::INTERVAL ? DecodeStat(c, raw, failed) : Decode(c.field, raw, &display, bind.base_url, failed);
	} else {
		auto stats = yyjson_obj_get(row, "stats");
		auto part = yyjson_obj_get(stats, KindName(c.kind));
		auto cell = c.kind == StatsKind::COUNT ? part : yyjson_obj_get(part, c.field.name.c_str());
		if (!cell) {
			throw IOException(kApi + string(" did not return ") + what);
		}
		raw = Text(cell);
		value = DecodeStat(c, raw, failed);
	}
	if (failed) { // one wrong number would be taken for the truth
		throw IOException(kApi + string(" returned something that is not a ") + c.type.ToString() + " as " + what);
	}
	return value;
}

unique_ptr<GlobalTableFunctionState> Init(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<StatsBind>();
	auto state = make_uniq<StatsState>();
	state->cols = input.column_ids;
	std::map<StatsKind, string> fields;
	bool count = false;
	for (auto &c : bind.columns) {
		if (c.kind == StatsKind::COUNT) {
			count = true;
			continue;
		}
		auto &list = fields[c.kind];
		if (("," + list + ",").find("," + c.field.name + ",") == string::npos) {
			list += (list.empty() ? "" : ",") + c.field.name;
		}
	}
	QueryParams params;
	if (!bind.query.empty()) {
		params.emplace_back("sysparm_query", bind.query);
	}
	if (count) {
		params.emplace_back("sysparm_count", "true");
	}
	for (auto &kv : fields) {
		params.emplace_back("sysparm_" + string(KindName(kv.first)) + (kv.first == StatsKind::GROUP ? "" : "_fields"), kv.second);
	}
	params.emplace_back("sysparm_display_value", "all");
	SnClient client(context, bind.creds);
	try {
		GetRows(client, "/api/now/stats/" + bind.table, params, state->doc, true);
	} catch (ForbiddenException &e) {
		ExplainForbiddenField(e, bind.creds, bind.table, bind.query);
		if (bind.from_sql) {
			throw IOException(e.own_words + ". Aggregating needs more rights than reading. SET servicenow_aggregate_pushdown = false, and "
			                                "DuckDB reads the records and counts them itself");
		}
		throw IOException(e.own_words + ". Aggregating needs more rights than reading. The same question as SQL on the table (SELECT ..., "
		                                "count(*) FROM " + bind.catalog + "." + bind.table + " GROUP BY ...) needs only read access");
	}
	const bool grouped = fields.count(StatsKind::GROUP) > 0;
	if (!grouped && state->doc.rows.size() != 1) { // a count(*) is one row, whatever the instance answers
		throw IOException(kApi + string(" returned ") + std::to_string(state->doc.rows.size()) + " results for " + bind.table + " instead of one");
	}
	return std::move(state);
}

void Scan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &bind = input.bind_data->Cast<StatsBind>();
	auto &state = input.global_state->Cast<StatsState>();
	idx_t n = 0;
	for (; state.pos < state.doc.rows.size() && n < STANDARD_VECTOR_SIZE; state.pos++, n++) {
		for (idx_t i = 0; i < state.cols.size(); i++) {
			output.SetValue(i, n, state.cols[i] < bind.columns.size() ? Cell(bind, bind.columns[state.cols[i]], state.doc.rows[state.pos])
			                                                         : Value::BIGINT(static_cast<int64_t>(state.pos)));
		}
	}
	duckdb_compat::SetChildCardinality(output, n);
}

//! A named argument that was given and is not NULL.
const Value *Argument(const TableFunctionBindInput &input, const string &name) {
	auto value = duckdb_compat::FindNamedParameter(input.named_parameters, name);
	return value && !value->IsNull() ? value : nullptr;
}

vector<string> Names(const TableFunctionBindInput &input, const string &argument) {
	vector<string> out;
	auto list = Argument(input, argument);
	if (!list) {
		return out;
	}
	for (auto &v : ListValue::GetChildren(*list)) {
		if (v.IsNull()) {
			throw BinderException(string(kName) + ": a field name in " + argument + " is NULL");
		}
		auto name = StringUtil::Lower(v.ToString());
		if (std::find(out.begin(), out.end(), name) != out.end()) {
			throw BinderException(string(kName) + ": " + name + " is named twice in " + argument);
		}
		out.push_back(std::move(name));
	}
	return out;
}

unique_ptr<FunctionData> Bind(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
                              duckdb_compat::BindNames &names) {
	auto bind = make_uniq<StatsBind>();
	if (input.inputs[0].IsNull() || input.inputs[1].IsNull()) {
		throw BinderException(string(kName) + ": the catalog and the table must not be NULL");
	}
	bind->catalog = input.inputs[0].ToString();
	bind->creds = CredentialsOf(context, bind->catalog);
	bind->base_url = ResolveInstance(context, bind->creds).base;
	auto schema = DescribeTable(context, bind->catalog, input.inputs[1].ToString());
	bind->table = schema.name;
	FieldResolver fields(context, kName, bind->catalog, schema);
	if (auto query = Argument(input, "query")) {
		bind->query = query->ToString();
	}
	auto count_argument = Argument(input, "count");
	const bool count = !count_argument || BooleanValue::Get(*count_argument);
	fields.CheckQuery(bind->query, "query");
	vector<string> column_names;
	for (auto kind : {StatsKind::GROUP, StatsKind::COUNT, StatsKind::SUM, StatsKind::AVG, StatsKind::MIN, StatsKind::MAX}) {
		if (kind == StatsKind::COUNT) {
			if (count) {
				bind->columns.push_back({kind, ColumnSpec(), LogicalType::BIGINT});
				column_names.emplace_back("count");
			}
			continue;
		}
		const string argument = KindName(kind);
		for (auto &name : Names(input, argument)) {
			StatsColumn c {kind, fields.Resolve(name, argument), LogicalType()};
			string reason;
			if (!StatsType(kind, c.field, c.type, reason)) {
				throw BinderException(string(kName) + ": " + argument + " := ['" + name + "'] is not possible: " + reason);
			}
			column_names.push_back(kind == StatsKind::GROUP ? name : argument + "_" + name);
			bind->columns.push_back(std::move(c));
		}
	}
	if (std::none_of(bind->columns.begin(), bind->columns.end(), [](const StatsColumn &c) { return c.kind != StatsKind::GROUP; })) {
		throw BinderException(string(kName) + ": nothing to compute: leave out count := false, or name fields in sum, avg, min or max");
	}
	for (idx_t i = 0; i < column_names.size(); i++) {
		if (std::find(column_names.begin(), column_names.begin() + i, column_names[i]) != column_names.begin() + i) {
			throw BinderException(string(kName) + ": the result would have two columns called " + column_names[i] +
			                      "; with a field of the name count, use count := false");
		}
		types.push_back(bind->columns[i].type);
	}
	duckdb_compat::AssignBindNames(names, column_names);
	return std::move(bind);
}

InsertionOrderPreservingMap<string> ToString(TableFunctionToStringInput &input) {
	auto &bind = input.bind_data->Cast<StatsBind>();
	InsertionOrderPreservingMap<string> result;
	result["Table"] = bind.table;
	result["Encoded Query"] = bind.query.empty() ? "none (all records)" : bind.query;
	string groups, aggregates;
	for (auto &c : bind.columns) {
		auto &list = c.kind == StatsKind::GROUP ? groups : aggregates;
		list += list.empty() ? "" : ", ";
		list += c.kind == StatsKind::GROUP ? c.field.name : c.kind == StatsKind::COUNT ? "count" : KindName(c.kind) + ("(" + c.field.name + ")");
	}
	if (!groups.empty()) {
		result["Groups"] = groups;
	}
	result["Aggregates"] = aggregates;
	return result;
}

unique_ptr<NodeStatistics> Cardinality(ClientContext &, const FunctionData *data) {
	auto &bind = data->Cast<StatsBind>();
	const bool grouped = !bind.columns.empty() && bind.columns[0].kind == StatsKind::GROUP;
	return make_uniq<NodeStatistics>(grouped ? 100 : 1);
}

} // namespace

bool StatsType(StatsKind kind, const ColumnSpec &field, LogicalType &type, string &reason) {
	const bool number = field.kind == SnKind::INTEGER || field.kind == SnKind::BIGINT || field.kind == SnKind::DOUBLE ||
	                    (field.kind == SnKind::CHOICE && field.internal_type == "integer");
	const bool exact = number && field.kind != SnKind::DOUBLE;
	if (kind == StatsKind::GROUP) {
		type = LogicalTypeOf(field.kind);
		reason = field.name + " is " + (field.kind == SnKind::LIST ? "a list" : "an amount of money");
		return field.kind != SnKind::LIST && field.kind != SnKind::CURRENCY;
	}
	if (field.kind == SnKind::CURRENCY) {
		type = kind == StatsKind::AVG ? LogicalType::DOUBLE : LogicalType::DECIMAL(38, 4);
		return true;
	}
	if (field.kind == SnKind::INTERVAL) {
		type = LogicalType::INTERVAL;
		return true;
	}
	if (kind == StatsKind::SUM || kind == StatsKind::AVG) {
		type = kind == StatsKind::SUM && exact ? LogicalType::HUGEINT : LogicalType::DOUBLE;
		reason = field.name + " is not a number (" + field.internal_type + ")";
		return number;
	}
	type = field.kind == SnKind::CHOICE ? LogicalType::INTEGER : LogicalTypeOf(field.kind);
	if (field.kind == SnKind::REFERENCE) {
		reason = "ServiceNow would compare the names of " + field.name + ", not its sys_id";
		return false;
	}
	reason = field.name + " is neither a number nor a time (" + field.internal_type + ")";
	return number || field.kind == SnKind::TIMESTAMP || field.kind == SnKind::DATE || field.kind == SnKind::TIME;
}

TableFunction StatsFunction() {
	TableFunction fn(kName, {LogicalType::VARCHAR, LogicalType::VARCHAR}, Scan, Bind, Init);
	fn.projection_pushdown = true;
	fn.to_string = ToString;
	fn.cardinality = Cardinality;
	return fn;
}

void RegisterAggregate(ExtensionLoader &loader) {
	auto fn = StatsFunction();
	duckdb_compat::AddNamedParameter(fn, "query", LogicalType::VARCHAR);
	duckdb_compat::AddNamedParameter(fn, "count", LogicalType::BOOLEAN);
	for (auto list : {"group_by", "sum", "avg", "min", "max"}) {
		duckdb_compat::AddNamedParameter(fn, list, LogicalType::LIST(LogicalType::VARCHAR));
	}
	CreateTableFunctionInfo info(Named(fn, {"catalog", "table"}));
	FunctionDescription d;
	d.parameter_names = {"catalog", "table"};
	d.description = "servicenow_aggregate(catalog, table, query := '...', group_by := [...], sum := [...], avg := [...], min := [...], "
	                "max := [...], count := true): counts and sums computed by the instance in one request. It also "
	                "counts records that row-level rules hide from you. query is an encoded query.";
	d.examples = {"SELECT priority.display, count FROM servicenow_aggregate('sn', 'incident', query := 'active=true', group_by := ['priority'])"};
	d.categories = {"servicenow"};
	info.descriptions.push_back(std::move(d));
	loader.RegisterFunction(std::move(info));
}

} // namespace servicenow
} // namespace duckdb
