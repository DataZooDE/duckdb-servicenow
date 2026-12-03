#include "sn_scan.hpp"
#include "sn_http.hpp"
#include "sn_meta.hpp"
#include "sn_types.hpp"
#include "sn_url.hpp"

#include "duckdb/common/types/interval.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb_compat.hpp"
#include "yyjson.hpp"

#include <cerrno>
#include <cstdlib>

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace servicenow {

namespace {

constexpr idx_t kDefaultPage = 1000;

struct ScanBind : public TableFunctionData {
	Credentials creds;
	TableSchema schema;
	string base_url;
	idx_t page_size = kDefaultPage;
};

//! RAW: sysparm_display_value=false, DISPLAY: true, ALL: all (HLD section 7.1).
enum class DisplayMode { RAW, DISPLAY, ALL };

struct ScanState : public GlobalTableFunctionState {
	~ScanState() override {
		if (doc) {
			yyjson_doc_free(doc);
		}
	}
	idx_t MaxThreads() const override {
		return 1;
	}

	unique_ptr<SnClient> client;
	vector<idx_t> cols; // schema column per output column; INVALID_INDEX for the row id
	string fields;
	DisplayMode mode = DisplayMode::RAW;

	mutex lock;
	string last_sys_id;
	bool done = false;
	yyjson_doc *doc = nullptr;
	vector<yyjson_val *> rows;
	idx_t pos = 0;
	int64_t row_id = 0;
	idx_t conversion_failures = 0;
};

string Text(yyjson_val *v) {
	if (!v) {
		return "";
	}
	if (yyjson_is_str(v)) {
		return string(yyjson_get_str(v), yyjson_get_len(v));
	}
	if (yyjson_is_bool(v)) {
		return yyjson_get_bool(v) ? "true" : "false";
	}
	if (yyjson_is_int(v)) {
		return std::to_string(yyjson_get_sint(v));
	}
	if (yyjson_is_real(v)) {
		return std::to_string(yyjson_get_real(v));
	}
	return "";
}

bool ParseInt(const string &s, int64_t &out) {
	if (s.empty()) {
		return false;
	}
	errno = 0;
	char *end = nullptr;
	auto v = std::strtoll(s.c_str(), &end, 10);
	if (errno || *end) {
		return false;
	}
	out = v;
	return true;
}

bool ParseDouble(const string &s, double &out) {
	if (s.empty()) {
		return false;
	}
	errno = 0;
	char *end = nullptr;
	out = std::strtod(s.c_str(), &end);
	return !errno && !*end;
}

Value ListOf(const std::vector<std::string> &items) {
	vector<Value> values;
	for (auto &i : items) {
		values.emplace_back(i);
	}
	return Value::LIST(LogicalType::VARCHAR, std::move(values));
}

//! One wire cell -> a DuckDB value; NULL for empty, NULL (and a failure count) for unparseable.
Value Decode(const ColumnSpec &c, const string &raw, const string *display, const string &base_url, bool &failed) {
	failed = false;
	if (raw.empty()) {
		return Value(LogicalTypeOf(c.kind));
	}
	auto fail = [&]() {
		failed = true;
		return Value(LogicalTypeOf(c.kind));
	};
	auto link_of = [&](const string &id) {
		return c.reference.empty() ? Value() : Value(base_url + TablePath(c.reference, "") + "/" + id);
	};
	switch (c.kind) {
	case SnKind::VARCHAR:
		return Value(raw);
	case SnKind::BOOLEAN: {
		bool b;
		return ParseBoolean(raw, b) ? Value::BOOLEAN(b) : fail();
	}
	case SnKind::INTEGER: {
		int64_t v;
		if (!ParseInt(raw, v) || v < NumericLimits<int32_t>::Minimum() || v > NumericLimits<int32_t>::Maximum()) {
			return fail();
		}
		return Value::INTEGER(static_cast<int32_t>(v));
	}
	case SnKind::BIGINT: {
		int64_t v;
		return ParseInt(raw, v) ? Value::BIGINT(v) : fail();
	}
	case SnKind::DOUBLE: {
		double v;
		return ParseDouble(raw, v) ? Value::DOUBLE(v) : fail();
	}
	case SnKind::CURRENCY: {
		Currency cur;
		if (!ParseCurrency(raw, cur)) {
			return fail();
		}
		Value amount;
		try { // DefaultTryCastAs differs between 1.5 and 2.0
			amount = Value(cur.amount).DefaultCastAs(LogicalType::DECIMAL(20, 4));
		} catch (std::exception &) {
			return fail();
		}
		child_list_t<Value> s = {{"amount", amount}, {"currency", cur.code.empty() ? Value() : Value(cur.code)}};
		return Value::STRUCT(std::move(s));
	}
	case SnKind::TIMESTAMP: {
		int64_t us;
		return ParseGlideDateTime(raw, us) ? Value::TIMESTAMPTZ(timestamp_tz_t(us)) : fail();
	}
	case SnKind::DATE: {
		int32_t days;
		return ParseGlideDate(raw, days) ? Value::DATE(date_t(days)) : fail();
	}
	case SnKind::TIME: {
		int64_t us;
		return ParseGlideTime(raw, us) ? Value::TIME(dtime_t(us)) : fail();
	}
	case SnKind::INTERVAL: {
		int64_t secs;
		if (!ParseGlideDuration(raw, secs)) {
			return fail();
		}
		interval_t i;
		i.months = 0;
		i.days = static_cast<int32_t>(secs / 86400);
		i.micros = (secs % 86400) * Interval::MICROS_PER_SEC;
		return Value::INTERVAL(i);
	}
	case SnKind::REFERENCE:
	case SnKind::CHOICE: {
		child_list_t<Value> s = {{"value", Value(raw)},
		                         {"display", display ? Value(*display) : Value()},
		                         {"link", c.kind == SnKind::REFERENCE ? link_of(raw) : Value()}};
		return Value::STRUCT(std::move(s));
	}
	case SnKind::LIST: {
		auto ids = SplitGlideList(raw);
		vector<Value> links;
		for (auto &id : ids) {
			links.push_back(c.reference.empty() ? Value() : link_of(id));
		}
		child_list_t<Value> s = {{"value", ListOf(ids)},
		                         {"display", display ? ListOf(SplitGlideList(*display)) : Value()},
		                         {"link", c.reference.empty() ? Value() : Value::LIST(LogicalType::VARCHAR, links)}};
		return Value::STRUCT(std::move(s));
	}
	}
	return Value(raw);
}

//! A reference/choice/list struct from its display value alone (sysparm_display_value=true).
Value DisplayOnly(const ColumnSpec &c, const string &display) {
	if (display.empty()) {
		return Value(LogicalTypeOf(c.kind));
	}
	if (c.kind == SnKind::LIST) {
		child_list_t<Value> s = {{"value", Value(LogicalType::LIST(LogicalType::VARCHAR))},
		                         {"display", ListOf(SplitGlideList(display))},
		                         {"link", Value(LogicalType::LIST(LogicalType::VARCHAR))}};
		return Value::STRUCT(std::move(s));
	}
	child_list_t<Value> s = {{"value", Value()}, {"display", Value(display)}, {"link", Value()}};
	return Value::STRUCT(std::move(s));
}

void FetchPage(ClientContext &, const ScanBind &bind, ScanState &state) {
	if (state.doc) {
		yyjson_doc_free(state.doc);
		state.doc = nullptr;
	}
	state.rows.clear();
	state.pos = 0;
	string q;
	if (!state.last_sys_id.empty()) {
		q = "sys_id>" + state.last_sys_id + "^";
	}
	q += "ORDERBYsys_id";
	auto path = TablePath(bind.schema.name);
	auto r = state.client->Get(path, {{"sysparm_query", q},
	                                  {"sysparm_fields", state.fields},
	                                  {"sysparm_limit", std::to_string(bind.page_size)},
	                                  {"sysparm_display_value", state.mode == DisplayMode::ALL       ? "all"
	                                                           : state.mode == DisplayMode::DISPLAY ? "true"
	                                                                                                : "false"},
	                                  {"sysparm_exclude_reference_link", "true"},
	                                  {"sysparm_no_count", "true"},
	                                  {"sysparm_suppress_pagination_header", "true"}});
	state.doc = yyjson_read(r.body.data(), r.body.size(), 0);
	auto result = state.doc ? yyjson_obj_get(yyjson_doc_get_root(state.doc), "result") : nullptr;
	if (!result || !yyjson_is_arr(result)) {
		throw IOException("ServiceNow: unexpected response to GET " + path + " (no JSON \"result\" array)");
	}
	size_t idx, max;
	yyjson_val *row;
	yyjson_arr_foreach(result, idx, max, row) {
		state.rows.push_back(row);
	}
	if (!state.rows.empty()) {
		auto id = yyjson_obj_get(state.rows.back(), "sys_id");
		if (state.mode == DisplayMode::ALL && id && yyjson_is_obj(id)) {
			id = yyjson_obj_get(id, "value");
		}
		state.last_sys_id = Text(id);
	}
	if (state.rows.size() < bind.page_size || state.last_sys_id.empty()) {
		state.done = true;
	}
}

bool IsStruct(SnKind k) {
	return k == SnKind::REFERENCE || k == SnKind::CHOICE || k == SnKind::LIST;
}

unique_ptr<GlobalTableFunctionState> InitGlobal(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<ScanBind>();
	auto state = make_uniq<ScanState>();
	state->client = make_uniq<SnClient>(context, bind.creds);
	bool has_sys_id = false;
	bool any_raw = false;     // a column that needs the wire value
	bool any_display = false; // a struct whose display member is read
	for (auto &index : input.column_indexes) {
		auto id = index.GetPrimaryIndex();
		if (id >= bind.schema.columns.size()) { // row id
			state->cols.push_back(DConstants::INVALID_INDEX);
			continue;
		}
		auto &c = bind.schema.columns[id];
		state->cols.push_back(id);
		state->fields += (state->fields.empty() ? "" : ",") + c.name;
		has_sys_id = has_sys_id || c.name == "sys_id";
		if (!IsStruct(c.kind)) {
			any_raw = any_raw || c.name != "sys_id"; // a GUID displays as itself
			continue;
		}
		// The struct members read (S-3): 0 value, 1 display, 2 link (built from the value).
		bool value = index.GetChildIndexes().empty(), display = value;
		for (auto &child : index.GetChildIndexes()) {
			value = value || child.GetPrimaryIndex() != 1;
			display = display || child.GetPrimaryIndex() == 1;
		}
		any_raw = any_raw || value;
		any_display = any_display || display;
	}
	if (!has_sys_id) {
		state->fields += string(state->fields.empty() ? "" : ",") + "sys_id";
	}
	state->mode = !any_display ? DisplayMode::RAW : any_raw ? DisplayMode::ALL : DisplayMode::DISPLAY;
	return std::move(state);
}

void Scan(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &bind = input.bind_data->Cast<ScanBind>();
	auto &state = input.global_state->Cast<ScanState>();
	lock_guard<mutex> guard(state.lock);
	idx_t out = 0;
	while (out < STANDARD_VECTOR_SIZE) {
		if (state.pos >= state.rows.size()) {
			if (state.done) {
				break;
			}
			FetchPage(context, bind, state);
			continue;
		}
		auto row = state.rows[state.pos++];
		for (idx_t i = 0; i < state.cols.size(); i++) {
			if (state.cols[i] == DConstants::INVALID_INDEX) {
				output.SetValue(i, out, Value::BIGINT(state.row_id));
				continue;
			}
			auto &c = bind.schema.columns[state.cols[i]];
			auto cell = yyjson_obj_get(row, c.name.c_str());
			string raw, disp;
			bool has_disp = false;
			if (state.mode == DisplayMode::ALL && cell && yyjson_is_obj(cell)) {
				raw = Text(yyjson_obj_get(cell, "value"));
				disp = Text(yyjson_obj_get(cell, "display_value"));
				has_disp = true;
			} else if (state.mode == DisplayMode::DISPLAY && IsStruct(c.kind)) {
				output.SetValue(i, out, DisplayOnly(c, Text(cell)));
				continue;
			} else {
				raw = Text(cell);
			}
			bool failed;
			output.SetValue(i, out, Decode(c, raw, has_disp ? &disp : nullptr, bind.base_url, failed));
			state.conversion_failures += failed;
		}
		state.row_id++;
		out++;
	}
	duckdb_compat::SetChildCardinality(output, out);
}

} // namespace

unique_ptr<FunctionData> MakeScanBind(ClientContext &context, const Credentials &creds, const TableSchema &schema) {
	auto bind = make_uniq<ScanBind>();
	bind->creds = creds;
	bind->schema = schema;
	bind->base_url = ResolveInstance(context, creds).base;
	Value page;
	if (duckdb_compat::TryGetContextSetting(context, "servicenow_page_size", page) && !page.IsNull()) {
		bind->page_size = MaxValue<idx_t>(1, page.GetValue<int64_t>());
	}
	return std::move(bind);
}

TableFunction ScanFunction() {
	TableFunction fn("servicenow_scan", {}, Scan, nullptr, InitGlobal);
	fn.projection_pushdown = true;
	return fn;
}

} // namespace servicenow
} // namespace duckdb
