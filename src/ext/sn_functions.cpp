// servicenow_choices, servicenow_request, servicenow_last_commit: functions that are not a table of the catalog.
#include "sn_catalog.hpp"
#include "sn_secret.hpp"
#include "sn_decode.hpp"
#include "sn_fields.hpp"
#include "sn_functions.hpp"
#include "sn_http.hpp"
#include "sn_paging.hpp"
#include "sn_result.hpp"
#include "sn_url.hpp"
#include "sn_write.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "utf8proc_wrapper.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb_compat.hpp"
#include "yyjson.hpp"

#include <algorithm>
#include <set>

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace servicenow {

namespace {

// --- servicenow_choices(catalog, table, field) ----------------------------------------------------

const char *const kChoices = "servicenow_choices";
//! More is not a choice list; a query that returns this many is cut off.
const idx_t kMaxChoices = 10000;

struct ChoicesBind : public TableFunctionData {
	Credentials creds;
	string catalog;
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
	auto last = path.substr(path.rfind('.') == string::npos ? 0 : path.rfind('.') + 1);
	if (path.find('.') != string::npos && (last == "value" || last == "display" || last == "link")) {
		auto base = path.substr(0, path.size() - last.size() - 1);
		throw BinderException(string(kChoices) + ": " + path + " is a member of the SQL column; name the field, '" + base +
		                      "', and select value and label from the result");
	}
	FieldResolver fields(context, kChoices, catalog, schema);
	auto field = fields.Resolve(path, "field");
	auto dot = path.rfind('.');
	if (dot != string::npos) { // a list belongs to the table that defines the field
		auto via = fields.Resolve(path.substr(0, dot), "field");
		throw BinderException(string(kChoices) + ": " + path + " is not a field of " + schema.name + " itself: ask for " + kChoices + "('" +
		                      catalog + "', '" + via.reference + "', '" + path.substr(dot + 1) + "')");
	}
	if (field.kind == SnKind::REFERENCE) {
		throw BinderException(string(kChoices) + ": " + field.name + " is a reference to " + field.reference + ": its values are the records "
		                      "of " + catalog + "." + field.reference + ", not a choice list");
	}
	bind->field = field.name;
	bind->catalog = catalog;
	types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::BOOLEAN,
	         LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR};
	duckdb_compat::AssignBindNames(names, {"value", "label", "sequence", "inactive", "dependent_value", "language", "defined_on"});
	return std::move(bind);
}

} // namespace

vector<Choice> NearestChoices(ClientContext &context, const Credentials &creds, const string &catalog, const string &table,
                              const std::vector<string> &chain, const string &field) {
	vector<Choice> result;
	string names;
	for (auto &t : chain) {
		names += (names.empty() ? "" : ",") + t;
	}
	SnClient client(context, creds);
	vector<unique_ptr<ResultDoc>> pages; // the rows point into their page
	vector<yyjson_val *> rows;
	// an instance may cap the page size: read on while it says there is more
	for (int64_t offset = 0; offset >= 0 && rows.size() < kMaxChoices;) {
		pages.push_back(make_uniq<ResultDoc>());
		HttpResponse r;
		try {
			r = GetRows(client, TablePath("sys_choice"),
			            {{"sysparm_query", "nameIN" + names + "^element=" + field + "^ORDERBYsys_id"},
			             {"sysparm_fields", "name,value,label,sequence,inactive,dependent_value,language"},
			             {"sysparm_display_value", "false"},
			             {"sysparm_exclude_reference_link", "true"},
			             {"sysparm_offset", std::to_string(offset)}, // with a count: without one there is no Link header
			             {"sysparm_suppress_pagination_header", "false"}, // it pages by Link; the query is short
			             {"sysparm_limit", std::to_string(kMaxChoices)}},
			            *pages.back());
		} catch (ForbiddenException &e) {
			throw IOException(e.own_words + ". The user of secret '" + creds.secret_name + "' may not read sys_choice, where the choice "
			                  "lists are: ask the administrator for read access to sys_choice");
		}
		rows.insert(rows.end(), pages.back()->rows.begin(), pages.back()->rows.end());
		auto next = NextOffset(r.Header("link"));
		const auto total = ParseCount(r.Header("x-total-count"));
		if (next <= offset && total > offset + static_cast<int64_t>(pages.back()->rows.size()) &&
		    pages.back()->rows.size() < kMaxChoices) { // a proxy dropped the Link header: never a list cut off
			throw IOException(string(kChoices) + ": the instance has " + std::to_string(total) + " entries for " + table + "." +
			                  field + " in sys_choice but did not say where the ones after " +
			                  std::to_string(offset + pages.back()->rows.size()) + " are (no Link header): a proxy between DuckDB and "
			                  "the instance may remove it; ask its operator to pass it on");
		}
		offset = next > offset ? next : -1;
	}
	if (rows.size() >= kMaxChoices) {
		throw IOException(string(kChoices) + ": " + table + "." + field + " has " + std::to_string(kMaxChoices) +
		                  " or more entries in sys_choice: that is not a choice list. Read them with servicenow_query('" + catalog +
		                  "', 'sys_choice', 'nameIN" + names + "^element=" + field + "')");
	}
	vector<Choice> all;
	for (auto row : rows) {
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
	for (auto t = chain.rbegin(); t != chain.rend() && result.empty(); ++t) {
		for (auto &c : all) {
			if (c.defined_on == *t) {
				result.push_back(c);
			}
		}
	}
	return result;
}

namespace {

unique_ptr<GlobalTableFunctionState> ChoicesInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<ChoicesBind>();
	auto state = make_uniq<ChoicesState>();
	state->rows = NearestChoices(context, bind.creds, bind.catalog, bind.table, bind.chain, bind.field);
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
		auto text = [](const string &v) { // empty is NULL, as in the tables
			return v.empty() ? Value(LogicalType::VARCHAR) : Value(v);
		};
		output.SetValue(0, n, text(c.value));
		output.SetValue(1, n, text(c.label));
		output.SetValue(2, n, c.sequence);
		output.SetValue(3, n, Value::BOOLEAN(c.inactive));
		output.SetValue(4, n, text(c.dependent_value));
		output.SetValue(5, n, text(c.language));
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

//! A query string as a MAP literal, with the values as they are meant: decoded and quoted for SQL.
string ParamsLiteral(const string &query) {
	auto decode = [](const string &text) {
		string out;
		for (size_t i = 0; i < text.size(); i++) {
			if (text[i] == '+') {
				out += ' ';
			} else if (text[i] == '%' && i + 2 < text.size() && StringUtil::CharacterIsHex(text[i + 1]) &&
			           StringUtil::CharacterIsHex(text[i + 2])) {
				out += static_cast<char>(std::stoi(text.substr(i + 1, 2), nullptr, 16));
				i += 2;
			} else {
				out += text[i];
			}
		}
		return StringUtil::Replace(out, "'", "''");
	};
	string map;
	std::set<string> seen;
	for (auto &pair : StringUtil::Split(query, '&')) {
		auto eq = pair.find('=');
		auto key = decode(pair.substr(0, eq));
		if (!seen.insert(key).second) {
			RequestError(key + " is in the query string twice; a MAP holds each name once. Join the values as the API expects them");
		}
		map += (map.empty() ? "" : ", ") + ("'" + key + "': '" + (eq == string::npos ? "" : decode(pair.substr(eq + 1))) + "'");
	}
	return "MAP {" + map + "}";
}

//! Only the instance's REST API, and nothing that could leave it once the instance or a proxy decodes the path.
void CheckPath(const string &catalog, const string &method, const string &path) {
	auto scheme = path.find("://");
	if (scheme != string::npos) { // the host is not dropped silently: it may name another instance
		auto start = path.find('/', scheme + 3);
		auto rest = start == string::npos ? string("/") : path.substr(start);
		auto query = rest.find('?');
		RequestError("give the path on the instance of '" + catalog + "', not a URL: " + kRequest + "('" + catalog + "', '" + method +
		             "', '" + rest.substr(0, query) + "'" +
		             (query == string::npos ? string() : ", params := " + ParamsLiteral(rest.substr(query + 1))) + ")");
	}
	auto query = path.find('?');
	if (query != string::npos) {
		RequestError("put the query string into params := " + ParamsLiteral(path.substr(query + 1)) + "; the values are encoded for you");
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
	for (auto bad : {"%2e", "%2f", "%5c", "%25", ";", "//", "/."}) { // a segment that starts with '.' could be '..' to a server
		if (StringUtil::Contains(lower, bad)) {
			RequestError("the path must not contain " + string(bad) + ": a server could read it as another path than the one written");
		}
	}
	for (size_t i = path.find('%'); i != string::npos; i = path.find('%', i + 1)) {
		if (i + 2 >= path.size() || !StringUtil::CharacterIsHex(path[i + 1]) || !StringUtil::CharacterIsHex(path[i + 2])) {
			RequestError("the path has a broken escape at character " + std::to_string(i + 1) + ": write % as %25 only in params");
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
	CheckPath(catalog, m, bind->path);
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
	// as for tables: the request is sent when the query runs, not when it commits
	if (m != "GET" && !access.writable) {
		RequestError("'" + catalog + "' is attached read-only. A " + m + " changes the instance; attach it once more for writing: ATTACH '" + AttachPath(bind->creds.instance) + "' AS " +
		             catalog + "_write (TYPE servicenow, SECRET " + bind->creds.secret_name + ", READ_ONLY false). The request is sent when the "
		             "query runs, and ROLLBACK does not undo it");
	}
	// a Batch API call carries its own methods: a DELETE in it is a DELETE. Every body is looked at, whatever its path
	// and method: the instance may route other spellings, versions and methods to the Batch API
	if (m != "GET" && m != "DELETE" && !access.allow_delete && !bind->body.empty()) {
		auto doc = yyjson_read(bind->body.c_str(), bind->body.size(), 0);
		bool deletes = false;
		auto list = doc ? yyjson_obj_get(yyjson_doc_get_root(doc), "rest_requests") : nullptr;
		size_t i, n;
		yyjson_val *sub;
		if (yyjson_is_arr(list)) {
			yyjson_arr_foreach(list, i, n, sub) {
				deletes = deletes || StringUtil::Upper(Text(yyjson_obj_get(sub, "method"))) == "DELETE";
			}
		}
		yyjson_doc_free(doc);
		if (deletes) {
			RequestError("'" + catalog + "' does not allow deletes, also not inside a Batch API call; attach it once more: ATTACH '" + AttachPath(bind->creds.instance) + "' AS " +
			             catalog + "_delete (TYPE servicenow, SECRET " + bind->creds.secret_name + ", READ_ONLY false, ALLOW_DELETE true)");
		}
	}
	if (m == "DELETE" && !access.allow_delete) {
		RequestError("'" + catalog + "' does not allow deletes; attach it once more: ATTACH '" + AttachPath(bind->creds.instance) + "' AS " + catalog + "_delete (TYPE servicenow, SECRET " +
		             bind->creds.secret_name + ", READ_ONLY false, ALLOW_DELETE true)");
	}
	types = {LogicalType::INTEGER, LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR), LogicalType::JSON()};
	duckdb_compat::AssignBindNames(names, {"http_status", "headers", "body"});
	return std::move(bind);
}

//! Text as it came if it is UTF-8; otherwise read as Latin-1, the charset of many proxy and error pages.
string Utf8(const string &text) {
	if (Utf8Proc::IsValid(text.c_str(), text.size())) {
		return text;
	}
	string out;
	for (unsigned char c : text) {
		if (c < 0x80) {
			out += static_cast<char>(c);
		} else {
			out += static_cast<char>(0xC0 | (c >> 6));
			out += static_cast<char>(0x80 | (c & 0x3F));
		}
	}
	return out;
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
	r.body = Utf8(client.Redact(r.body));
	std::map<string, string> headers;
	for (auto &h : r.headers) {
		headers[Utf8(h.first)] = Utf8(client.Redact(h.second));
	}
	r.headers = std::move(headers);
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

//! The outcome log: one row per change the last writing COMMIT of this connection sent or held back.
struct LastCommitState : public GlobalTableFunctionState {
	string instance;
	std::vector<Change> changes; // a copy, taken when the query runs (a prepared statement binds once)
	idx_t next = 0;
};

unique_ptr<FunctionData> LastCommitBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &types,
                                        duckdb_compat::BindNames &names) {
	types = {LogicalType::BIGINT,  LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	         LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::VARCHAR,
	         LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::JSON(), LogicalType::VARCHAR, LogicalType::VARCHAR};
	duckdb_compat::AssignBindNames(names, {"seq", "instance", "table_name", "op", "route", "sys_id", "status", "verification",
	                                       "http_status", "error_message", "error_detail", "transform_status", "ire_result",
	                                       "target_table", "target_sys_id"});
	return make_uniq<TableFunctionData>();
}

unique_ptr<GlobalTableFunctionState> LastCommitInit(ClientContext &context, TableFunctionInitInput &) {
	auto state = make_uniq<LastCommitState>();
	auto log = CommitLog::Get(context);
	lock_guard<mutex> guard(log->lock);
	state->instance = log->instance;
	state->changes = log->changes;
	return std::move(state);
}

void LastCommitScan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<LastCommitState>();
	auto &data = state;
	idx_t n = 0;
	auto text = [](const string &s) { return s.empty() ? Value() : Value(s); };
	for (; state.next < data.changes.size() && n < STANDARD_VECTOR_SIZE; state.next++, n++) {
		auto &c = data.changes[state.next];
		output.SetValue(0, n, Value::BIGINT(static_cast<int64_t>(state.next + 1)));
		output.SetValue(1, n, data.instance.empty() ? Value() : Value(data.instance));
		output.SetValue(2, n, Value(c.table));
		output.SetValue(3, n, Value(OpName(c.op)));
		output.SetValue(4, n, Value(c.route == Route::IMPORT_SET ? "import_set" : c.route == Route::IRE ? "ire" : "table"));
		output.SetValue(5, n, text(c.sys_id));
		output.SetValue(6, n, text(OutcomeName(c.status)));
		output.SetValue(7, n, text(VerificationName(c.verification)));
		output.SetValue(8, n, c.http_status ? Value::INTEGER(c.http_status) : Value(LogicalType::INTEGER));
		output.SetValue(9, n, text(c.error_message));
		output.SetValue(10, n, text(c.error_detail));
		output.SetValue(11, n, text(c.transform_status));
		output.SetValue(12, n, c.ire_result.empty() ? Value(LogicalType::JSON()) : Value(c.ire_result).DefaultCastAs(LogicalType::JSON()));
		output.SetValue(13, n, text(c.target_table));
		output.SetValue(14, n, text(c.target_sys_id));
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
	         "list of the table itself, or of the nearest table it extends that has one. Retired entries are marked inactive. All "
	         "languages and dependent values come: filter language (and dependent_value) before joining.",
	         "SELECT value, label FROM servicenow_choices('sn', 'incident', 'state') WHERE NOT inactive AND language = 'en'");
	loader.RegisterFunction(std::move(choices_info));

	TableFunction request(kRequest, {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR}, RequestScan, RequestBindFn,
	                      RequestInit);
	duckdb_compat::AddNamedParameter(request, "body", LogicalType::VARCHAR);
	duckdb_compat::AddNamedParameter(request, "params", LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR));
	request.to_string = RequestToString;
	CreateTableFunctionInfo request_info(Named(request, {"catalog", "method", "path"}));
	Describe(request_info, {"catalog", "method", "path"},
	         "servicenow_request(catalog, method, path, body := '...', params := MAP {...}): one call of the instance's REST API with the "
	         "login of the ATTACH; http_status, headers (lower-case names) and body (JSON). Other methods than GET need READ_ONLY false, "
	         "DELETE also ALLOW_DELETE true. They are sent when the query runs, not at COMMIT, and repeated only after a 429, which the "
	         "instance refused before doing anything; ROLLBACK does not undo them.",
	         "SELECT body->'$.result' FROM servicenow_request('sn', 'GET', '/api/now/table/sys_user', params := MAP {'sysparm_limit': '5'})");
	loader.RegisterFunction(std::move(request_info));

	TableFunction last_commit("servicenow_last_commit", {}, LastCommitScan, LastCommitBind, LastCommitInit);
	CreateTableFunctionInfo last_info(last_commit);
	Describe(last_info, {},
	         "servicenow_last_commit(): one row per change that the last COMMIT with INSERT, UPDATE or DELETE on a ServiceNow catalog "
	         "sent, on this connection: status applied, rejected, unknown or skipped (not sent); verification matched, different or "
	         "unverifiable (what ServiceNow stored). Kept until the next such COMMIT. Calls of servicenow_request are not listed.",
	         "SELECT op, sys_id, status, verification, error_message FROM servicenow_last_commit() WHERE status <> 'applied' OR "
	         "verification = 'different'");
	loader.RegisterFunction(std::move(last_info));
}

} // namespace servicenow
} // namespace duckdb
