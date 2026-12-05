// servicenow_choices, servicenow_request, servicenow_last_commit: functions that are not a table of the catalog (HLD section 5.3).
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

// --- servicenow_request(catalog, method, path, body := ..., params := MAP {...}) ------------------

const char *const kRequest = "servicenow_request";

struct RequestBind : public TableFunctionData {
	Credentials creds;
	string method, path, body;
	QueryParams params;
};

struct RequestState : public GlobalTableFunctionState {
	HttpResponse response;
	bool done = false;
};

[[noreturn]] void RequestError(const string &text) {
	throw BinderException(string(kRequest) + ": " + text);
}

//! Only the instance's REST API, and nothing that could leave it once the instance or a proxy decodes the path.
void CheckPath(const string &path) {
	auto query = path.find('?');
	if (query != string::npos) {
		string map;
		for (auto &pair : StringUtil::Split(path.substr(query + 1), '&')) {
			auto eq = pair.find('=');
			map += (map.empty() ? "" : ", ") + ("'" + pair.substr(0, eq) + "': '" + (eq == string::npos ? "" : pair.substr(eq + 1)) + "'");
		}
		RequestError("put the query string into params := MAP {" + map + "}; the values are encoded for you");
	}
	if (!StringUtil::StartsWith(path, "/api/")) {
		RequestError("the path must start with /api/: it is sent to the instance of the ATTACH, as in /api/now/table/incident");
	}
	const auto lower = StringUtil::Lower(path);
	for (auto c : path) {
		if (static_cast<unsigned char>(c) <= ' ' || c == 0x7f || c == '\\' || c == '#') {
			RequestError("the path must not contain spaces, control characters, '\\' or '#': encode them, as in %20");
		}
	}
	for (auto bad : {"%2e", "%2f", "%5c", "//", "/./", "/../"}) {
		if (StringUtil::Contains(lower + "/", bad)) {
			RequestError("the path must not contain " + string(bad) + ": it could name another path than the one written");
		}
	}
}

unique_ptr<FunctionData> RequestBindFn(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
                                       duckdb_compat::BindNames &names) {
	for (auto &v : input.inputs) {
		if (v.IsNull()) {
			RequestError("the catalog, the method and the path must not be NULL");
		}
	}
	auto bind = make_uniq<RequestBind>();
	const auto catalog = input.inputs[0].ToString();
	const auto access = AccessOf(context, catalog);
	bind->creds = CredentialsOf(context, catalog);
	bind->method = StringUtil::Upper(input.inputs[1].ToString());
	bind->path = input.inputs[2].ToString();
	const auto &m = bind->method;
	if (m != "GET" && m != "POST" && m != "PUT" && m != "PATCH" && m != "DELETE") {
		RequestError("the method must be GET, POST, PUT, PATCH or DELETE, not " + m);
	}
	CheckPath(bind->path);
	auto body = duckdb_compat::FindNamedParameter(input.named_parameters, "body");
	if (body && !body->IsNull()) {
		if (m == "GET" || m == "DELETE") {
			RequestError("a " + m + " has no body");
		}
		bind->body = body->ToString();
	}
	auto params = duckdb_compat::FindNamedParameter(input.named_parameters, "params");
	if (params && !params->IsNull()) {
		for (auto &entry : ListValue::GetChildren(*params)) {
			auto &kv = StructValue::GetChildren(entry);
			if (kv[1].IsNull()) {
				RequestError("the value of " + kv[0].ToString() + " in params is NULL");
			}
			bind->params.emplace_back(kv[0].ToString(), kv[1].ToString());
		}
	}
	// as for tables (BR-6, BR-45): the request is sent when the query runs, not when it commits
	if (m != "GET" && !access.writable) {
		RequestError("'" + catalog + "' is attached read-only. A " + m + " changes the instance: ATTACH it with READ_ONLY false. It is "
		             "sent at once and not undone by ROLLBACK");
	}
	if (m == "DELETE" && !access.allow_delete) {
		RequestError("'" + catalog + "' does not allow deletes: ATTACH it with ALLOW_DELETE true");
	}
	types = {LogicalType::INTEGER, LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR), LogicalType::JSON()};
	duckdb_compat::AssignBindNames(names, {"status", "headers", "body"});
	return std::move(bind);
}

unique_ptr<GlobalTableFunctionState> RequestInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<RequestBind>();
	auto state = make_uniq<RequestState>();
	SnClient client(context, bind.creds);
	try {
		state->response = client.SendRaw(bind.method, bind.path, bind.params, bind.body, "application/json");
	} catch (IOException &e) {
		if (bind.method == "GET") {
			throw;
		}
		throw IOException(string(e.what()) + ". The instance may have received the " + bind.method + ": check before sending it again");
	}
	auto &r = state->response;
	r.body = client.Redact(r.body);
	for (auto &h : r.headers) {
		h.second = client.Redact(h.second);
	}
	return std::move(state);
}

//! The body as JSON: as it came, or as a JSON string if it is not JSON.
Value JsonBody(const string &body) {
	if (body.empty()) {
		return Value(LogicalType::JSON());
	}
	if (auto doc = yyjson_read(body.data(), body.size(), 0)) {
		yyjson_doc_free(doc);
		return Value(body).DefaultCastAs(LogicalType::JSON());
	}
	auto doc = yyjson_mut_doc_new(nullptr);
	yyjson_mut_doc_set_root(doc, yyjson_mut_strncpy(doc, body.data(), body.size()));
	size_t len;
	auto text = yyjson_mut_write(doc, 0, &len);
	Value out = text ? Value(string(text, len)).DefaultCastAs(LogicalType::JSON()) : Value(LogicalType::JSON());
	free(text);
	yyjson_mut_doc_free(doc);
	return out;
}

void RequestScan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<RequestState>();
	if (state.done) {
		duckdb_compat::SetChildCardinality(output, 0);
		return;
	}
	state.done = true;
	auto &r = state.response;
	vector<Value> keys, values;
	for (auto &h : r.headers) {
		if (h.first != "set-cookie") { // the session's: never kept or sent again, not data
			keys.emplace_back(h.first);
			values.emplace_back(h.second);
		}
	}
	output.SetValue(0, 0, Value::INTEGER(r.status));
	output.SetValue(1, 0, Value::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR, std::move(keys), std::move(values)));
	output.SetValue(2, 0, JsonBody(r.body));
	duckdb_compat::SetChildCardinality(output, 1);
}

InsertionOrderPreservingMap<string> RequestToString(TableFunctionToStringInput &input) {
	auto &bind = input.bind_data->Cast<RequestBind>();
	InsertionOrderPreservingMap<string> result;
	result["Request"] = bind.method + " " + bind.path + (bind.params.empty() ? "" : "?" + QueryString(bind.params));
	return result;
}

// --- servicenow_last_commit() ---------------------------------------------------------------------

//! The outcome log of HLD section 10.1. The write path (Phase 9) fills it; until then there is nothing to report.
unique_ptr<FunctionData> LastCommitBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &types,
                                        duckdb_compat::BindNames &names) {
	types = {LogicalType::BIGINT,  LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	         LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::INTEGER,
	         LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::JSON()};
	duckdb_compat::AssignBindNames(names, {"seq", "instance", "table", "op", "route", "sys_id", "status", "http_status", "error_message",
	                                       "error_detail", "transform_status", "ire_result"});
	return make_uniq<TableFunctionData>();
}

void LastCommitScan(ClientContext &, TableFunctionInput &, DataChunk &output) {
	duckdb_compat::SetChildCardinality(output, 0);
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

	TableFunction request(kRequest, {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR}, RequestScan, RequestBindFn,
	                      RequestInit);
	duckdb_compat::AddNamedParameter(request, "body", LogicalType::VARCHAR);
	duckdb_compat::AddNamedParameter(request, "params", LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR));
	request.to_string = RequestToString;
	CreateTableFunctionInfo request_info(Named(request, {"catalog", "method", "path"}));
	Describe(request_info, {"catalog", "method", "path"},
	         "servicenow_request(catalog, method, path, body := '...', params := MAP {...}): one call of the instance's REST API with the "
	         "login of the ATTACH; status, headers and body (JSON). Other methods than GET need READ_ONLY false, DELETE also "
	         "ALLOW_DELETE true; they are sent once, when the query runs, and ROLLBACK does not undo them.",
	         "SELECT body->'$.result' FROM servicenow_request('sn', 'GET', '/api/now/table/sys_user', params := MAP {'sysparm_limit': '5'})");
	loader.RegisterFunction(std::move(request_info));

	TableFunction last_commit("servicenow_last_commit", {}, LastCommitScan, LastCommitBind);
	CreateTableFunctionInfo last_info(last_commit);
	Describe(last_info, {},
	         "servicenow_last_commit(): one row per change of the last COMMIT on this connection that wrote to ServiceNow: applied, "
	         "rejected or unknown, with the instance's answer. Empty until a COMMIT has written.",
	         "SELECT op, sys_id, status, error_message FROM servicenow_last_commit() WHERE status <> 'applied'");
	loader.RegisterFunction(std::move(last_info));
}

} // namespace servicenow
} // namespace duckdb
