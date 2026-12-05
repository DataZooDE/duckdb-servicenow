// servicenow_choices: functions that are not a table of the catalog (HLD section 5.3).
#include "sn_catalog.hpp"
#include "sn_secret.hpp"
#include "sn_decode.hpp"
#include "sn_fields.hpp"
#include "sn_functions.hpp"
#include "sn_http.hpp"
#include "sn_result.hpp"
#include "sn_url.hpp"

#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb_compat.hpp"
#include "yyjson.hpp"

#include <algorithm>

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace servicenow {

namespace {

// --- servicenow_choices(catalog, table, field) ----------------------------------------------------

const char *const kChoices = "servicenow_choices";
//! More is not a choice list; a query that returns this many is cut off.
const idx_t kMaxChoices = 10000;

struct Choice {
	string value, label, dependent_value, language, defined_on;
	Value sequence;
	bool inactive = false;
};

struct ChoicesBind : public TableFunctionData {
	Credentials creds;
	std::vector<string> chain; // root first, the table last
	string table, field;
};

struct ChoicesState : public GlobalTableFunctionState {
	vector<Choice> rows;
	idx_t pos = 0;
};

unique_ptr<FunctionData> ChoicesBindFn(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
                                       duckdb_compat::BindNames &names) {
	for (auto &v : input.inputs) {
		if (v.IsNull()) {
			throw BinderException(string(kChoices) + ": the catalog, the table and the field must not be NULL");
		}
	}
	auto bind = make_uniq<ChoicesBind>();
	const auto catalog = input.inputs[0].ToString();
	auto schema = DescribeTable(context, catalog, input.inputs[1].ToString());
	bind->creds = CredentialsOf(context, catalog);
	bind->table = schema.name;
	bind->chain = schema.chain;
	const auto path = StringUtil::Lower(input.inputs[2].ToString());
	FieldResolver fields(context, kChoices, catalog, schema);
	auto field = fields.Resolve(path, "field");
	auto dot = path.rfind('.');
	if (dot != string::npos) { // a list belongs to the table that defines the field
		auto via = fields.Resolve(path.substr(0, dot), "field");
		throw BinderException(string(kChoices) + ": " + path + " is not a field of " + schema.name + " itself: ask for " + kChoices + "('" +
		                      catalog + "', '" + via.reference + "', '" + path.substr(dot + 1) + "')");
	}
	bind->field = field.name;
	types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::BOOLEAN,
	         LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR};
	duckdb_compat::AssignBindNames(names, {"value", "label", "sequence", "inactive", "dependent_value", "language", "defined_on"});
	return std::move(bind);
}

unique_ptr<GlobalTableFunctionState> ChoicesInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<ChoicesBind>();
	auto state = make_uniq<ChoicesState>();
	string names;
	for (auto &t : bind.chain) {
		names += (names.empty() ? "" : ",") + t;
	}
	SnClient client(context, bind.creds);
	ResultDoc doc;
	try {
		GetRows(client, TablePath("sys_choice"),
		        {{"sysparm_query", "nameIN" + names + "^element=" + bind.field},
		         {"sysparm_fields", "name,value,label,sequence,inactive,dependent_value,language"},
		         {"sysparm_display_value", "false"},
		         {"sysparm_exclude_reference_link", "true"},
		         {"sysparm_no_count", "true"},
		         {"sysparm_limit", std::to_string(kMaxChoices)}},
		        doc);
	} catch (ForbiddenException &e) {
		throw IOException(e.own_words + ". The user of secret '" + bind.creds.secret_name + "' may not read sys_choice, where the choice "
		                  "lists are: ask the administrator for read access to sys_choice");
	}
	if (doc.rows.size() >= kMaxChoices) {
		throw IOException(string(kChoices) + ": " + bind.table + "." + bind.field + " has " + std::to_string(kMaxChoices) +
		                  " or more entries in sys_choice: that is not a choice list. Read them with servicenow_query('...', "
		                  "'sys_choice', 'name=" + bind.table + "^element=" + bind.field + "')");
	}
	vector<Choice> all;
	for (auto row : doc.rows) {
		Choice c;
		c.defined_on = Text(yyjson_obj_get(row, "name"));
		c.value = Text(yyjson_obj_get(row, "value"));
		c.label = Text(yyjson_obj_get(row, "label"));
		c.dependent_value = Text(yyjson_obj_get(row, "dependent_value"));
		c.language = Text(yyjson_obj_get(row, "language"));
		c.inactive = Text(yyjson_obj_get(row, "inactive")) == "true";
		int64_t sequence;
		c.sequence = ParseInt(Text(yyjson_obj_get(row, "sequence")), sequence) && sequence >= NumericLimits<int32_t>::Minimum() &&
		                     sequence <= NumericLimits<int32_t>::Maximum()
		                 ? Value::INTEGER(static_cast<int32_t>(sequence))
		                 : Value(LogicalType::INTEGER);
		all.push_back(std::move(c));
	}
	// the nearest table that has a list: as the instance shows it on a form of this table
	for (auto t = bind.chain.rbegin(); t != bind.chain.rend() && state->rows.empty(); ++t) {
		for (auto &c : all) {
			if (c.defined_on == *t) {
				state->rows.push_back(c);
			}
		}
	}
	std::stable_sort(state->rows.begin(), state->rows.end(), [](const Choice &a, const Choice &b) {
		if (a.language != b.language) {
			return a.language < b.language;
		}
		if (a.sequence.IsNull() != b.sequence.IsNull()) {
			return b.sequence.IsNull();
		}
		if (!a.sequence.IsNull() && a.sequence != b.sequence) {
			return IntegerValue::Get(a.sequence) < IntegerValue::Get(b.sequence);
		}
		return a.value < b.value;
	});
	return std::move(state);
}

void ChoicesScan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<ChoicesState>();
	idx_t n = 0;
	for (; state.pos < state.rows.size() && n < STANDARD_VECTOR_SIZE; state.pos++, n++) {
		auto &c = state.rows[state.pos];
		output.SetValue(0, n, Value(c.value));
		output.SetValue(1, n, Value(c.label));
		output.SetValue(2, n, c.sequence);
		output.SetValue(3, n, Value::BOOLEAN(c.inactive));
		output.SetValue(4, n, Value(c.dependent_value));
		output.SetValue(5, n, Value(c.language));
		output.SetValue(6, n, Value(c.defined_on));
	}
	duckdb_compat::SetChildCardinality(output, n);
}

void Describe(CreateTableFunctionInfo &info, vector<string> parameters, string description, string example) {
	FunctionDescription d;
	d.parameter_names = std::move(parameters);
	d.description = std::move(description);
	d.examples = {std::move(example)};
	d.categories = {"servicenow"};
	info.descriptions.push_back(std::move(d));
}

} // namespace

void RegisterFunctions(ExtensionLoader &loader) {
	TableFunction choices(kChoices, {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR}, ChoicesScan, ChoicesBindFn,
	                      ChoicesInit);
	CreateTableFunctionInfo choices_info(Named(choices, {"catalog", "table", "field"}));
	Describe(choices_info, {"catalog", "table", "field"},
	         "servicenow_choices(catalog, table, field): the choice list of a field (sys_choice), as a form of the table shows it: the "
	         "list of the table itself, or of the nearest table it extends that has one. Retired entries are marked inactive.",
	         "SELECT value, label FROM servicenow_choices('sn', 'incident', 'state') WHERE NOT inactive");
	loader.RegisterFunction(std::move(choices_info));
}

} // namespace servicenow
} // namespace duckdb
