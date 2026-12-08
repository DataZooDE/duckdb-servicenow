#include "sn_scan.hpp"
#include "sn_catalog.hpp"
#include "sn_decode.hpp"
#include "sn_encoded_query.hpp"
#include "sn_fields.hpp"
#include "sn_functions.hpp"
#include "sn_expression.hpp"
#include "sn_http.hpp"
#include "sn_meta.hpp"
#include "sn_page_size.hpp"
#include "sn_paging.hpp"
#include "sn_partition.hpp"
#include "sn_pushdown.hpp"
#include "sn_result.hpp"
#include "sn_types.hpp"
#include "sn_url.hpp"

#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/planner/expression/bound_between_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb_compat.hpp"
#include "yyjson.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <set>

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace servicenow {

namespace {

constexpr idx_t kMaxLoggedFailures = 10000;
// several streams (docs/design/parallel-scans.md)
constexpr double kMinRestMs = 4000;
constexpr double kMinPages = 3;
constexpr idx_t kRangesPerStream = 4;
constexpr idx_t kMaxTopRows = 1000;
constexpr idx_t kFirstTopRows = 100;
constexpr idx_t kMoreTopRows = 10000;
constexpr double kSlowFactor = 3; // per row, against the first page
//! ... and slow for a person as well.
double SlowMs() {
	static const double ms = [] {
		auto text = std::getenv("SERVICENOW_SLOW_PAGE_MS"); // for tests
		return text ? std::atof(text) : 2000.0;
	}();
	return ms;
}
//! Instances and proxies refuse URLs beyond about 8 KB. A filter or field list past its share (URL-encoded)
//! is not sent: DuckDB filters locally, or the instance returns all fields. The result is the same.
constexpr idx_t kMaxQueryBytes = 5000;
constexpr idx_t kMaxFieldBytes = 2500; // about 150 columns

//! Unparseable wire values of this connection's scans (servicenow_conversion_failures()).
struct ConversionLog : public ClientContextState {
	struct Entry {
		string table, column, sys_id, value, duckdb_type;
	};
	mutex lock;
	std::deque<Entry> entries;

	void Add(Entry e) {
		lock_guard<mutex> guard(lock);
		if (entries.size() >= kMaxLoggedFailures) {
			entries.pop_front();
		}
		entries.push_back(std::move(e));
	}
	static shared_ptr<ConversionLog> Get(ClientContext &context) {
		return context.registered_state->GetOrCreate<ConversionLog>("servicenow_conversion_log");
	}
};

struct ScanBind : public TableFunctionData {
	Credentials creds;
	TableSchema schema;
	string base_url;
	idx_t page_size = 0;  // 0: by the number of columns requested
	idx_t first_page = 0; // rows of the first page when a LIMIT needs no more; 0: a normal page
	idx_t max_streams = 1;
	idx_t top_rows = 0; // ORDER BY the column `top` ... LIMIT top_rows (docs/design/aggregates-topn.md); 0: no
	idx_t top = 0;
	bool top_desc = false;
	int64_t threshold = -1; // rows; -1: by the time that remains
	bool pushdown = true;
	optional_ptr<TableCatalogEntry> entry; // the catalog table, for UPDATE/DELETE binding
	string pushed_query; // encoded query from the WHERE clause, without the keyset part
	std::set<string> conditions; // the parts of both queries: DuckDB may offer a filter it keeps more than once
	string optional_query; // narrows the result further where the instance allows it; DuckDB checks these filters in any case
	string raw_query;      // servicenow_query(): written by the user; ^NQ groups get every other condition each
	idx_t groups = 1;      // of raw_query

	//! The encoded query for `conditions` on top of the user's.
	string Within(const string &conditions) const {
		return AndEachGroup(raw_query, conditions);
	}
};

string And(const string &a, const string &b) {
	return a.empty() || b.empty() ? a + b : a + "^" + b;
}

//! RAW: sysparm_display_value=false, DISPLAY: true, ALL: all.
enum class DisplayMode { RAW, DISPLAY, ALL };

//! One key range being read, page by page.
struct Stream {
	unique_ptr<SnClient> client;
	KeyRange range;
	PageCursor cursor;
	bool uncounted = false; // after a page whose rows were all hidden: a total says nothing about the next page
	ResultDoc page;
	idx_t pos = 0;
	idx_t slow_pages = 0; // in a row
};

struct ScanState : public GlobalTableFunctionState {
	~ScanState() override {
		if (governor) {
			lock_guard<mutex> guard(governor->lock);
			governor->governor.RemoveScan(static_cast<uint32_t>(announced));
		}
	}
	idx_t MaxThreads() const override {
		return streams;
	}

	vector<idx_t> cols; // schema column per output column; INVALID_INDEX for the row id
	string query; // the encoded query without the keyset part
	string fields;
	DisplayMode mode = DisplayMode::RAW;
	shared_ptr<ConversionLog> failures;
	idx_t streams = 1;
	idx_t announced = 1;
	shared_ptr<SharedGovernor> governor;
	double ms_per_row = 0; // of the first page, when nothing else was running for this scan

	std::atomic<bool> stop {false}; // a stream failed
	std::atomic<int64_t> row_id {0};
	std::atomic<idx_t> page_size {0}; // smaller after a page the instance did not manage

	mutex lock; // for these
	unique_ptr<Stream> first; // has read a page already
	RangeQueue ranges;
};

struct ScanLocal : public LocalTableFunctionState {
	unique_ptr<Stream> stream;
};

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

string SysId(yyjson_val *row) {
	auto id = yyjson_obj_get(row, "sys_id");
	return Text(id && yyjson_is_obj(id) ? yyjson_obj_get(id, "value") : id);
}

//! Reads the next page of the stream's range. `limit`: rows to ask for, when a LIMIT needs fewer than a page.
void FetchPage(const ScanBind &bind, ScanState &state, Stream &stream, idx_t limit = 0) {
	stream.pos = 0;
	const idx_t page_size = state.page_size;
	limit = limit == 0 ? page_size : MinValue(limit, page_size);
	auto path = TablePath(bind.schema.name);
	auto keys = RangeQuery(stream.range, stream.cursor.last_sys_id);
	if (!keys.empty()) {
		keys.pop_back(); // its '^'
	}
	QueryParams params = {{"sysparm_query", And(bind.Within(And(state.query, keys)), "ORDERBYsys_id")},
	                      {"sysparm_display_value", state.mode == DisplayMode::ALL       ? "all"
	                                                : state.mode == DisplayMode::DISPLAY ? "true"
	                                                                                     : "false"},
	                      {"sysparm_exclude_reference_link", "true"},
	                      // the total of what is left (hidden rows included) ends a scan without one more request; it costs
	                      // 0 to 30 ms on an instance, the extra request about 0.2 s (measured)
	                      {"sysparm_no_count", stream.uncounted ? "true" : "false"}};
	if (state.fields.size() <= kMaxFieldBytes) {
		params.emplace_back("sysparm_fields", state.fields);
	}
	if (stream.cursor.offset > 0) {
		params.emplace_back("sysparm_offset", std::to_string(stream.cursor.offset));
	}
	params.emplace_back("sysparm_limit", "");
	HttpResponse r;
	while (true) {
		params.back().second = std::to_string(limit);
		try {
			r = GetRows(*stream.client, path, params, stream.page);
			break;
		} catch (PageTooHeavy &e) {
			auto smaller = e.kind == PageTooHeavy::BYTES ? SmallerPage(limit, 1) : SmallerPage(limit);
			if (smaller == 0 && e.kind == PageTooHeavy::TIMEOUT) {
				stream.client->ReportHeavy(false); // cannot be the size: the usual retries
				continue;
			}
			if (smaller == 0) {
				throw IOException(e.text + ". Even a page of " + std::to_string(limit) + " row" + (limit == 1 ? "" : "s") + " was too much: use a narrower filter or fewer columns");
			}
			stream.client->Sleep(250);
			limit = smaller; // from the same record on
			idx_t now = state.page_size;
			while (now > limit && !state.page_size.compare_exchange_weak(now, limit)) {
			}
		}
	}
	stream.client->ReportHeavy(true);
	auto &rows = stream.page.rows;
	auto previous = stream.cursor.last_sys_id;
	for (auto row : rows) {
		auto id = SysId(row);
		const bool in_order = !IsHexId(previous) || !IsHexId(id) || previous < id;
		previous = id;
		if (!InRange(stream.range, id) || !in_order) {
			throw IOException("ServiceNow table " + bind.schema.name +
			                  " returned records outside the key range it was asked for; SET servicenow_max_streams = 1 to read it "
			                  "with one stream");
		}
	}
	if (!rows.empty() && !IsSafeKey(previous)) { // it goes into the next query
		throw IOException("ServiceNow table " + bind.schema.name + " has a record whose sys_id cannot be used in a query");
	}
	const bool counted = !stream.uncounted;
	CheckStep(stream.cursor.Advance(rows.size(), limit, rows.empty() ? string() : SysId(rows.back()), r.Header("link"),
	                                ParseCount(r.Header("x-total-count")), counted),
	          bind.schema.name);
	if (counted && rows.empty() && !stream.cursor.done) {
		stream.uncounted = true; // the next request steps over hidden rows the way it did before counts
	} else if (!rows.empty()) {
		stream.uncounted = false;
	}
}

//! After a page of a range with a lot more to read: cuts off work for other streams (or for itself, later).
void ShareWork(ScanState &state, Stream &stream) {
	auto &rows = stream.page.rows;
	if (state.streams < 2 || stream.cursor.done || rows.size() < 2) {
		return;
	}
	auto from = SysId(rows.front()), to = SysId(rows.back());
	lock_guard<mutex> guard(state.lock);
	state.ranges.Share(stream.range, rows.size(), from, to, state.streams);
}

//! An integer or date-time cell as a number that sorts like it. False: empty or not valid, which DuckDB reads as NULL.
bool SortKey(const ColumnSpec &c, yyjson_val *row, int64_t &key, string &wire) {
	auto cell = yyjson_obj_get(row, c.name.c_str());
	wire = Text(cell && yyjson_is_obj(cell) ? yyjson_obj_get(cell, "value") : cell);
	if (c.kind == SnKind::TIMESTAMP) {
		return ParseGlideDateTime(wire, key);
	}
	if (!ParseInt(wire, key) || (c.kind == SnKind::INTEGER && (key < NumericLimits<int32_t>::Minimum() || key > NumericLimits<int32_t>::Maximum()))) {
		return false;
	}
	wire = std::to_string(key);
	return true;
}

//! ORDER BY c DESC LIMIT n: the instance names records it would return first, whatever its order is worth. With v the n-th largest
//! of their values, every row of the result has c >= v. "" when this does not work: then all records are read.
string TopBound(ClientContext &context, const ScanBind &bind, const string &query) {
	auto &c = bind.schema.columns[bind.top];
	try {
		SnClient client(context, bind.creds);
		client.BeQuick(10);
		// more than n, because rights may hide some of them: one field of 100 records takes no longer than of 10
		for (auto limit : {MaxValue<idx_t>(kFirstTopRows, bind.top_rows * 2), kMoreTopRows}) {
			ResultDoc page;
			auto r = GetRows(client, TablePath(bind.schema.name),
			                 {{"sysparm_query", And(bind.Within(And(query, c.name + "ISNOTEMPTY")), "ORDERBY" + string(bind.top_desc ? "DESC" : "") + c.name)},
			                  {"sysparm_display_value", "false"},
			                  {"sysparm_exclude_reference_link", "true"},
			                  {"sysparm_no_count", "true"},
			                  {"sysparm_fields", c.name},
			                  {"sysparm_limit", std::to_string(limit)}},
			                 page);
			std::vector<std::pair<int64_t, string>> values;
			for (auto row : page.rows) {
				int64_t key;
				string wire;
				if (SortKey(c, row, key, wire)) {
					values.emplace_back(key, wire);
				}
			}
			if (values.size() >= bind.top_rows) {
				auto nth = values.begin() + static_cast<std::ptrdiff_t>(bind.top_rows - 1);
				std::nth_element(values.begin(), nth, values.end(), [&](const std::pair<int64_t, string> &a, const std::pair<int64_t, string> &b) {
					return bind.top_desc ? a.first > b.first : a.first < b.first;
				});
				return c.name + (bind.top_desc ? ">=" : "<=") + nth->second;
			}
			const auto raw = ParseCount(r.Header("x-total-count")); // without a count: the records before rights hid some
			if (raw >= 0 && raw < static_cast<int64_t>(limit)) {
				return ""; // there are no more
			}
		}
	} catch (const InterruptException &) {
		throw;
	} catch (std::exception &) { // a shortcut only
	}
	return "";
}

//! Reads the first page with the bound. False: not enough records any more, so it proves nothing.
bool FirstPageOfTop(const ScanBind &bind, ScanState &state, Stream &stream, const string &bound) {
	const auto query = state.query;
	state.query = And(query, bound);
	FetchPage(bind, state, stream);
	idx_t found = 0;
	for (auto row : stream.page.rows) {
		int64_t key;
		string wire;
		found += SortKey(bind.schema.columns[bind.top], row, key, wire);
	}
	if (found >= bind.top_rows) {
		return true;
	}
	state.query = query;
	stream.cursor = PageCursor();
	return false;
}

//! Reads the first page and decides from it whether several streams are worth it.
void Plan(ClientContext &context, const ScanBind &bind, ScanState &state) {
	state.first = make_uniq<Stream>();
	auto &stream = *state.first;
	stream.client = make_uniq<SnClient>(context, bind.creds);
	stream.client->ReportHeavy(true);
	state.governor = stream.client->Governed();
	state.announced = bind.max_streams;
	{
		lock_guard<mutex> guard(state.governor->lock);
		state.governor->governor.AddScan(static_cast<uint32_t>(state.announced));
	}
	stream.client->ServeScan(state.stop);
	state.query = And(bind.pushed_query, bind.optional_query);
	try {
		auto bound = bind.top_rows > 0 && bind.top_rows <= state.page_size ? TopBound(context, bind, state.query) : string();
		if (bound.empty() || !FirstPageOfTop(bind, state, stream, bound)) {
			FetchPage(bind, state, stream, bind.first_page);
		}
	} catch (ForbiddenException &e) {
		if (bind.optional_query.empty()) {
			ExplainForbiddenField(e, bind.creds, bind.schema.name, bind.Within(bind.pushed_query));
			throw;
		}
		state.query = bind.pushed_query;
		try {
			FetchPage(bind, state, stream, bind.first_page);
		} catch (ForbiddenException &again) {
			ExplainForbiddenField(again, bind.creds, bind.schema.name, bind.Within(bind.pushed_query));
			throw;
		}
	}
	const double ms = stream.client->LastMs();
	auto &rows = stream.page.rows;
	if (bind.max_streams < 2 || stream.cursor.done || rows.size() < 2) {
		return;
	}
	const auto n = static_cast<double>(rows.size());
	auto last = SysId(rows.back());
	double rest = EstimateRest(rows.size(), SysId(rows.front()), last, "");
	if (bind.first_page > 0) { // a LIMIT is all that is needed
		rest = MinValue(rest, MaxValue(0.0, static_cast<double>(bind.first_page) - n));
	}
	const double pages = rest / n;
	if (bind.threshold >= 0 ? rest <= static_cast<double>(bind.threshold)
	                        : pages <= kMinPages || pages * ms <= kMinRestMs) {
		return;
	}
	state.ms_per_row = ms / n;
	state.streams = bind.max_streams;
	// the key space in equal parts; a part that turns out to be dense is cut again (ShareWork)
	auto parts = MinValue(static_cast<double>(bind.max_streams * kRangesPerStream), MaxValue(2.0, pages));
	state.ranges.Push(SliceAfter(last, static_cast<uint64_t>(parts)));
	stream.cursor.done = true;
}

bool IsStruct(SnKind k) {
	return k == SnKind::REFERENCE || k == SnKind::CHOICE || k == SnKind::LIST;
}

unique_ptr<GlobalTableFunctionState> InitGlobal(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<ScanBind>();
	auto state = make_uniq<ScanState>();
	state->failures = ConversionLog::Get(context);
	bool has_sys_id = false;
	bool any_raw = false;     // a column that needs the wire value
	bool any_display = false; // a struct whose display member is read
	idx_t displayed = 0;      // structs whose display member is read: each costs a display cell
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
		displayed += display;
	}
	if (!has_sys_id) {
		state->fields += string(state->fields.empty() ? "" : ",") + "sys_id";
	}
	const bool all_fields = state->fields.size() > kMaxFieldBytes;
	const idx_t fields = all_fields ? bind.schema.columns.size() : StringUtil::Split(state->fields, ',').size();
	state->page_size = bind.page_size > 0 ? bind.page_size
	                                      : PageSizeFor(fields, any_display ? (all_fields ? fields : displayed) : 0);
	if (bind.page_size == 0 && bind.top_rows > state->page_size) { // a large page is still less than all records
		state->page_size = bind.top_rows;
	}
	state->mode = !any_display ? DisplayMode::RAW : any_raw ? DisplayMode::ALL : DisplayMode::DISPLAY;
	Plan(context, bind, *state);
	return std::move(state);
}

unique_ptr<LocalTableFunctionState> InitLocal(ExecutionContext &, TableFunctionInitInput &, GlobalTableFunctionState *) {
	return make_uniq<ScanLocal>();
}

//! The stream's next page with rows, going on with the next range when one is read. False: no work left. Never waits for
//! another stream: after a LIMIT, DuckDB stops calling without a word.
bool NextPage(ClientContext &context, const ScanBind &bind, ScanState &state, unique_ptr<Stream> &stream) {
	while (true) {
		if (!stream || stream->cursor.done) {
			lock_guard<mutex> guard(state.lock);
			if (state.first) {
				stream = std::move(state.first);
				if (!stream->page.rows.empty()) {
					return true;
				}
				continue;
			}
			KeyRange range;
			if (!state.ranges.Take(range)) {
				return false;
			}
			if (!stream) {
				stream = make_uniq<Stream>();
			}
			stream->range = std::move(range);
			stream->cursor = PageCursor();
		}
		if (!stream->client) {
			stream->client = make_uniq<SnClient>(context, bind.creds);
			stream->client->ReportHeavy(true);
			stream->client->ServeScan(state.stop);
		}
		FetchPage(bind, state, *stream);
		const auto n = stream->page.rows.size();
		if (state.streams > 1 && n * 2 >= state.page_size) {
			const double ms = stream->client->LastMs();
			const bool slow = ms > SlowMs() && ms > kSlowFactor * state.ms_per_row * static_cast<double>(n);
			stream->slow_pages = slow ? stream->slow_pages + 1 : 0;
			if (stream->slow_pages == 2) {
				stream->client->ReportSlow();
				stream->slow_pages = 0;
			}
		}
		ShareWork(state, *stream);
		if (n > 0) {
			return true;
		}
	}
}

void Scan(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &bind = input.bind_data->Cast<ScanBind>();
	auto &state = input.global_state->Cast<ScanState>();
	auto &local = input.local_state->Cast<ScanLocal>();
	if (!local.stream || local.stream->pos >= local.stream->page.rows.size()) {
		try {
			if (!NextPage(context, bind, state, local.stream)) {
				duckdb_compat::SetChildCardinality(output, 0);
				return;
			}
		} catch (StreamStopped &) { // the stream that failed reports why
			duckdb_compat::SetChildCardinality(output, 0);
			return;
		} catch (...) {
			state.stop = true;
			throw;
		}
	}
	// to the end of the page at most: a LIMIT may be satisfied, and the next page takes a while
	auto &stream = *local.stream;
	const idx_t count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, stream.page.rows.size() - stream.pos);
	const auto row_id = state.row_id.fetch_add(static_cast<int64_t>(count));
	if (bind.first_page > 0 && static_cast<idx_t>(row_id) + count >= bind.first_page) {
		state.stop = true; // the LIMIT directly above needs no more: do not wait for streams that pause
	}
	for (idx_t out = 0; out < count; out++) {
		auto row = stream.page.rows[stream.pos++];
		for (idx_t i = 0; i < state.cols.size(); i++) {
			if (state.cols[i] == DConstants::INVALID_INDEX) { // a table's row id is the sys_id; servicenow_query numbers rows
				output.SetValue(i, out, output.data[i].GetType().id() == LogicalTypeId::VARCHAR
				                            ? Value(SysId(row))
				                            : Value::BIGINT(row_id + static_cast<int64_t>(out)));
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
			if (failed) {
				state.failures->Add({bind.schema.name, c.name, SysId(row), raw, LogicalTypeOf(c.kind).ToString()});
			}
		}
	}
	duckdb_compat::SetChildCardinality(output, count);
}


// --- WHERE clause -> Pred (DuckDB 1.5 and 2.0 expression shapes) -----------------------------------
struct Target {
	string column;
	const ColumnSpec *spec = nullptr;
	Member member = Member::NONE;
};

bool TargetOf(const Expression &e, const LogicalGet &get, const ScanBind &bind, Target &out) {
	if (e.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
		auto &binding = compat::BindingOf(e.Cast<BoundColumnRefExpression>(), 0);
		auto proj = compat::IndexOf(binding.column_index);
		auto &ids = get.GetColumnIds();
		if (proj >= ids.size()) {
			return false;
		}
		auto col = ids[proj].GetPrimaryIndex();
		if (col >= bind.schema.columns.size() || ids[proj].HasChildren()) {
			return false;
		}
		out.spec = &bind.schema.columns[col];
		out.column = out.spec->name;
		return true;
	}
	if (e.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
		auto &f = e.Cast<BoundFunctionExpression>();
		auto name = compat::FunctionName(f, 0);
		auto &children = compat::Children(f, 0);
		if ((name != "struct_extract" && name != "struct_extract_at") || children.size() != 2 ||
		    children[1]->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
			return false;
		}
		if (!TargetOf(*children[0], get, bind, out) || out.member != Member::NONE) {
			return false;
		}
		auto key = duckdb_compat::ConstantValue(children[1]->Cast<BoundConstantExpression>());
		string member = key.type().id() == LogicalTypeId::VARCHAR ? StringUtil::Lower(key.ToString())
		                : key.ToString() == "1"                     ? "value"
		                : key.ToString() == "2"                     ? "display"
		                : key.ToString() == "3"                     ? "link"
		                                                            : "";
		out.member = member == "value" ? Member::VALUE : member == "display" ? Member::DISPLAY
		             : member == "link"  ? Member::LINK
		                                 : Member::NONE;
		return out.member != Member::NONE;
	}
	return false;
}

//! A constant in the instance's wire format, or false.
bool TimeLiteral(const Value &v, PredOp op, string &out);

bool Literal(const Expression &e, string &out, PredOp op = PredOp::EQ) {
	if (e.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
		return false;
	}
	auto &v = duckdb_compat::ConstantValue(e.Cast<BoundConstantExpression>());
	if (v.IsNull()) {
		return false;
	}
	switch (v.type().id()) {
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::TIMESTAMP: {
		return TimeLiteral(v, op, out);
	}
	case LogicalTypeId::DATE:
		out = Date::ToString(v.GetValueUnsafe<date_t>());
		return out.size() == 10;
	case LogicalTypeId::BOOLEAN:
		out = BooleanValue::Get(v) ? "true" : "false";
		return true;
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::DOUBLE:
	case LogicalTypeId::FLOAT:
		out = v.ToString();
		return std::isfinite(v.GetValue<double>());
	case LogicalTypeId::DECIMAL:
	case LogicalTypeId::VARCHAR:
		out = v.ToString();
		return true;
	default:
		return false;
	}
}

//! The wire has whole seconds, so `col >= 12:00:00.5` is exactly `col >= 12:00:01` there (now() always
//! carries microseconds). Returns false for = and <>, which a fraction can never satisfy / always does.
bool TimeLiteral(const Value &v, PredOp op, string &out) {
	auto ts = v.GetValueUnsafe<timestamp_t>();
	if (ts == timestamp_t::infinity() || ts == timestamp_t::ninfinity()) {
		return false;
	}
	auto us = Timestamp::GetEpochMicroSeconds(ts);
	auto fraction = us % Interval::MICROS_PER_SEC;
	if (fraction < 0) {
		fraction += Interval::MICROS_PER_SEC;
	}
	if (fraction != 0) {
		if (op == PredOp::GE || op == PredOp::LT) {
			us += Interval::MICROS_PER_SEC - fraction;
		} else if (op == PredOp::GT || op == PredOp::LE) {
			us -= fraction;
		} else {
			return false;
		}
	}
	out = Timestamp::ToString(Timestamp::FromEpochMicroSeconds(us));
	return out.size() == 19;
}

PredOp Flip(PredOp op) {
	switch (op) {
	case PredOp::LT:
		return PredOp::GT;
	case PredOp::LE:
		return PredOp::GE;
	case PredOp::GT:
		return PredOp::LT;
	case PredOp::GE:
		return PredOp::LE;
	default:
		return op;
	}
}

//! `active` / `NOT active`: a bare boolean column is a predicate of its own.
bool BareBoolean(const Expression &e, const LogicalGet &get, const ScanBind &bind, Pred &out) {
	auto *column = &e;
	bool negated = e.GetExpressionClass() == ExpressionClass::BOUND_OPERATOR &&
	               e.GetExpressionType() == ExpressionType::OPERATOR_NOT;
	if (negated) {
		auto &children = compat::Children(e.Cast<BoundOperatorExpression>(), 0);
		column = children[0].get();
	}
	Target t;
	if (column->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF || !TargetOf(*column, get, bind, t) ||
	    t.spec->kind != SnKind::BOOLEAN) {
		return false;
	}
	out.op = PredOp::EQ;
	out.column = t.column;
	out.values = {negated ? "false" : "true"};
	return true;
}

bool ToPred(const Expression &e, const LogicalGet &get, const ScanBind &bind, Pred &out) {
	auto type = e.GetExpressionType();
	if (BareBoolean(e, get, bind, out)) {
		return true;
	}
	if (e.GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION &&
	    (type == ExpressionType::CONJUNCTION_AND || type == ExpressionType::CONJUNCTION_OR)) {
		out.op = type == ExpressionType::CONJUNCTION_AND ? PredOp::AND : PredOp::OR;
		for (auto &child : compat::Children(e.Cast<BoundConjunctionExpression>(), 0)) {
			Pred p;
			if (!ToPred(*child, get, bind, p)) {
				if (out.op == PredOp::OR) {
					return false;
				}
				out.partial = true; // the rest of an AND still narrows the transfer, but DuckDB must re-check it
				continue;
			}
			out.children.push_back(std::move(p));
		}
		return !out.children.empty();
	}
	PredOp op;
	switch (type) {
	case ExpressionType::COMPARE_BETWEEN: { // also what DuckDB makes of `c >= a AND c < b`
		auto b = compat::Between<BoundBetweenExpression>(e, 0);
		Target t;
		string lower, upper;
		const auto lo = b.lower_inclusive ? PredOp::GE : PredOp::GT, hi = b.upper_inclusive ? PredOp::LE : PredOp::LT;
		if (!b.input || !TargetOf(*b.input, get, bind, t) || !Literal(*b.lower, lower, lo) ||
		    !Literal(*b.upper, upper, hi)) {
			return false;
		}
		out.op = PredOp::AND;
		for (auto &side : {std::make_pair(lo, lower), std::make_pair(hi, upper)}) {
			Pred p;
			p.op = side.first;
			p.column = t.column;
			p.member = t.member;
			p.values = {side.second};
			out.children.push_back(std::move(p));
		}
		return true;
	}
	case ExpressionType::COMPARE_EQUAL:
		op = PredOp::EQ;
		break;
	case ExpressionType::COMPARE_NOTEQUAL:
		op = PredOp::NE;
		break;
	case ExpressionType::COMPARE_LESSTHAN:
		op = PredOp::LT;
		break;
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		op = PredOp::LE;
		break;
	case ExpressionType::COMPARE_GREATERTHAN:
		op = PredOp::GT;
		break;
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		op = PredOp::GE;
		break;
	case ExpressionType::OPERATOR_IS_NULL:
	case ExpressionType::OPERATOR_IS_NOT_NULL:
	case ExpressionType::COMPARE_IN: {
		if (e.GetExpressionClass() != ExpressionClass::BOUND_OPERATOR) {
			return false;
		}
		auto &children = compat::Children(e.Cast<BoundOperatorExpression>(), 0);
		Target t;
		if (children.empty() || !TargetOf(*children[0], get, bind, t)) {
			return false;
		}
		out.column = t.column;
		out.member = t.member;
		if (type != ExpressionType::COMPARE_IN) {
			out.op = type == ExpressionType::OPERATOR_IS_NULL ? PredOp::IS_NULL : PredOp::IS_NOT_NULL;
			return children.size() == 1;
		}
		out.op = PredOp::IN;
		for (idx_t i = 1; i < children.size(); i++) {
			string lit;
			if (!Literal(*children[i], lit)) {
				return false;
			}
			out.values.push_back(lit);
		}
		return !out.values.empty();
	}
	case ExpressionType::BOUND_FUNCTION: {
		// prefix/suffix/contains: what LIKE 'x%', '%x', '%x%' become
		if (e.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
			return false;
		}
		auto &f = e.Cast<BoundFunctionExpression>();
		auto name = compat::FunctionName(f, 0);
		auto &children = compat::Children(f, 0);
		Target t;
		string lit;
		if (children.size() != 2 || !TargetOf(*children[0], get, bind, t) || !Literal(*children[1], lit)) {
			return false;
		}
		out.op = name == "prefix" ? PredOp::STARTSWITH : name == "suffix" ? PredOp::ENDSWITH : PredOp::CONTAINS;
		if (name != "prefix" && name != "suffix" && name != "contains") {
			return false;
		}
		out.column = t.column;
		out.member = t.member;
		out.values = {lit};
		return true;
	}
	default:
		return false;
	}
	auto sides = compat::ComparisonSides<BoundComparisonExpression>(e, 0);
	if (!sides.first || !sides.second) {
		return false;
	}
	Target t;
	string lit;
	if (TargetOf(*sides.first, get, bind, t) && Literal(*sides.second, lit, op)) {
		out.op = op;
	} else if (TargetOf(*sides.second, get, bind, t) && Literal(*sides.first, lit, Flip(op))) {
		out.op = Flip(op);
	} else {
		return false;
	}
	out.column = t.column;
	out.member = t.member;
	out.values = {lit};
	return true;
}

//! `ref.value = 'Abel Tuter'`: the value of a reference is the referenced record's sys_id, which never holds a space, so such a
//! literal matches nothing. Refused with the fix, before anything is sent (servicenow_check_reference_values = false allows it,
//! for a reference field whose key is another field).
void CheckReferenceValues(const Pred &p, const TableSchema &schema) {
	for (auto &child : p.children) {
		CheckReferenceValues(child, schema);
	}
	if (p.member != Member::VALUE || (p.op != PredOp::EQ && p.op != PredOp::IN)) {
		return;
	}
	const ColumnSpec *c = nullptr;
	for (auto &col : schema.columns) {
		c = col.name == p.column ? &col : c;
	}
	if (!c || c->kind != SnKind::REFERENCE) {
		return;
	}
	for (auto &v : p.values) {
		if (v.find_first_of(" \t") != string::npos) {
			throw InvalidInputException("%s.value is the sys_id of the %s record, so '%s' matches nothing: compare the name with "
			                            "%s.display = '%s'",
			                            p.column, c->reference.empty() ? string("referenced") : c->reference, v, p.column, v);
		}
	}
}

void PushdownComplexFilter(ClientContext &context, LogicalGet &get, FunctionData *bind_data,
                           vector<unique_ptr<Expression>> &filters) {
	auto &bind = bind_data->Cast<ScanBind>();
	Value check;
	const bool check_values = !duckdb_compat::TryGetContextSetting(context, "servicenow_check_reference_values", check) ||
	                          check.IsNull() || BooleanValue::Get(check);
	if (check_values) { // whether or not anything is pushed: the filter matches nothing either way
		for (auto &f : filters) {
			Pred p;
			if (ToPred(*f, get, bind, p)) {
				CheckReferenceValues(p, bind.schema);
			}
		}
	}
	if (!bind.pushdown) {
		return;
	}
	auto display_of = [&](const string &table) {
		return ShownField(context, *bind.entry, table);
	};
	vector<Translation> parts, optional;
	idx_t bytes = UrlEncode(bind.Within(And(bind.pushed_query, bind.optional_query))).size();
	for (idx_t i = 0; i < filters.size();) {
		Pred p;
		Translation t;
		if (ToPred(*filters[i], get, bind, p)) {
			t = Translate(p, bind.schema, display_of);
			auto size = (UrlEncode(t.query).size() + 3) * bind.groups; // and the '^' in front, in each group
			if (t.pushed != Pushed::REFUSED && bind.conditions.count(t.query)) {
				t.query.clear(); // is sent already
			} else if (bytes + size > kMaxQueryBytes) {
				t = Translation();
			} else if (t.pushed != Pushed::REFUSED) {
				bytes += size;
				bind.conditions.insert(t.query);
			}
		}
		(t.optional ? optional : parts).push_back(t);
		if (t.pushed == Pushed::EXACT) {
			filters.erase(filters.begin() + i); // claimed: the instance applies it exactly
		} else {
			i++;
		}
	}
	bind.pushed_query = And(bind.pushed_query, JoinConjuncts(parts));
	bind.optional_query = And(bind.optional_query, JoinConjuncts(optional));
}

//! Planning must not cost a request, so this is a guess: a ServiceNow table is not one row (DuckDB's default),
//! and each condition sent narrows it.
unique_ptr<NodeStatistics> Cardinality(ClientContext &, const FunctionData *bind_data) {
	auto &bind = bind_data->Cast<ScanBind>();
	return make_uniq<NodeStatistics>(bind.Within(And(bind.pushed_query, bind.optional_query)).empty() ? 100000 : 10000);
}

InsertionOrderPreservingMap<string> ToString(TableFunctionToStringInput &input) {
	InsertionOrderPreservingMap<string> result;
	auto &bind = input.bind_data->Cast<ScanBind>();
	result["Table"] = bind.schema.name;
	auto query = bind.Within(And(bind.pushed_query, bind.optional_query));
	result["Encoded Query"] = query.empty() ? "none (reads the whole table)" : query;
	if (bind.top_rows > 0) {
		result["First Rows"] = std::to_string(bind.top_rows) + " by " + bind.schema.columns[bind.top].name + (bind.top_desc ? " DESC" : "");
	}
	return result;
}

} // namespace

unique_ptr<FunctionData> MakeScanBind(ClientContext &context, const Credentials &creds, const TableSchema &schema,
                                      TableCatalogEntry &entry) {
	auto bind = make_uniq<ScanBind>();
	bind->entry = &entry;
	bind->creds = creds;
	bind->schema = schema;
	bind->base_url = ResolveInstance(context, creds).base;
	Value page;
	if (duckdb_compat::TryGetContextSetting(context, "servicenow_page_size", page) && !page.IsNull()) {
		bind->page_size = page.GetValue<int64_t>();
	}
	Value v;
	if (duckdb_compat::TryGetContextSetting(context, "servicenow_max_streams", v) && !v.IsNull()) {
		bind->max_streams = v.GetValue<uint64_t>();
	}
	if (duckdb_compat::TryGetContextSetting(context, "servicenow_partition_threshold", v) && !v.IsNull()) {
		bind->threshold = v.GetValue<int64_t>();
	}
	Value pushdown;
	if (duckdb_compat::TryGetContextSetting(context, "servicenow_pushdown", pushdown) && !pushdown.IsNull()) {
		bind->pushdown = BooleanValue::Get(pushdown);
	}
	return std::move(bind);
}

namespace {
struct FailuresState : public GlobalTableFunctionState {
	vector<ConversionLog::Entry> rows;
	idx_t offset = 0;
};

unique_ptr<FunctionData> FailuresBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &types,
                                      duckdb_compat::BindNames &names) {
	types = vector<LogicalType>(5, LogicalType::VARCHAR);
	duckdb_compat::AssignBindNames(names, {"table_name", "column_name", "sys_id", "value", "duckdb_type"});
	return make_uniq<TableFunctionData>();
}

unique_ptr<GlobalTableFunctionState> FailuresInit(ClientContext &context, TableFunctionInitInput &) {
	auto state = make_uniq<FailuresState>();
	auto log = ConversionLog::Get(context);
	lock_guard<mutex> guard(log->lock);
	state->rows.assign(log->entries.begin(), log->entries.end());
	return std::move(state);
}

void FailuresScan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<FailuresState>();
	idx_t n = 0;
	for (; state.offset < state.rows.size() && n < STANDARD_VECTOR_SIZE; state.offset++, n++) {
		auto &e = state.rows[state.offset];
		output.SetValue(0, n, Value(e.table));
		output.SetValue(1, n, Value(e.column));
		output.SetValue(2, n, e.sys_id.empty() ? Value() : Value(e.sys_id));
		output.SetValue(3, n, Value(e.value));
		output.SetValue(4, n, Value(e.duckdb_type));
	}
	duckdb_compat::SetChildCardinality(output, n);
}
} // namespace

namespace {
const char *const kQuery = "servicenow_query";

unique_ptr<FunctionData> QueryBind(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
                                   duckdb_compat::BindNames &names) {
	for (auto &v : input.inputs) {
		if (v.IsNull()) {
			throw BinderException(string(kQuery) + ": the catalog, the table and the encoded query must not be NULL");
		}
	}
	const auto catalog = input.inputs[0].ToString();
	auto &entry = CatalogTable(context, catalog, input.inputs[1].ToString());
	auto schema = DescribeTable(context, catalog, duckdb_compat::Str(entry.name));
	// "Copy query" on a list adds how the list is sorted; the scan reads in the order of sys_id, SQL sorts. A trailing '^' must go:
	// '^^' is a '^' in a value, so the conditions of the scan would become part of the last value
	string raw, error;
	if (!NormalizeQuery(WithoutOrdering(input.inputs[2].ToString()), raw, error)) {
		throw BinderException(string(kQuery) + ": " + error + " in encoded_query. An instance would ignore the ^NQ and AND the rest");
	}
	const auto groups = QueryGroups(raw);
	const string key = "sys_id>" + string(32, 'f') + "^sys_id<" + string(32, 'f');
	const auto bytes = UrlEncode(And(AndEachGroup(raw, key), "ORDERBYsys_id")).size();
	if (bytes > kMaxQueryBytes) {
		throw BinderException(string(kQuery) + ": the encoded query is too long for one request (" + std::to_string(bytes) +
		                      " bytes encoded, once the extension's paging condition is added to each of its " + std::to_string(groups.size()) +
		                      " ^NQ groups; at most " +
		                      std::to_string(kMaxQueryBytes) + "). Split it into several calls joined with UNION");
	}
	FieldResolver(context, kQuery, catalog, schema).CheckQuery(raw, "encoded_query");
	auto data = MakeScanBind(context, CredentialsOf(context, catalog), schema, entry);
	auto &bind = static_cast<ScanBind &>(*data);
	bind.raw_query = raw;
	bind.groups = groups.size();
	vector<string> column_names;
	for (auto &c : entry.GetColumns().Logical()) {
		column_names.push_back(duckdb_compat::Str(c.Name()));
		types.push_back(c.Type());
	}
	duckdb_compat::AssignBindNames(names, column_names);
	return data;
}
} // namespace

void RegisterScanFunctions(ExtensionLoader &loader) {
	{
		TableFunction query(kQuery, {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR}, Scan, QueryBind, InitGlobal,
		                    InitLocal);
		ForbidSerialization(query);
		query.projection_pushdown = true;
		query.pushdown_complex_filter = PushdownComplexFilter;
		query.cardinality = Cardinality;
		query.to_string = ToString;
		CreateTableFunctionInfo query_info(Named(query, {"catalog", "table", "encoded_query"}));
		FunctionDescription d;
		d.parameter_names = {"catalog", "table", "encoded_query"};
		d.description = "servicenow_query(catalog, table, encoded_query): the records of an encoded query, with the columns of the table. "
		                "Fields and operators the instance would ignore are an error. ^NQ is OR; a WHERE on the result applies to "
		                "all of it.";
		d.examples = {"SELECT number, priority.display FROM servicenow_query('sn', 'incident', 'active=true^priority=1^NQcategory=network')"};
		d.categories = {"servicenow"};
		query_info.descriptions.push_back(std::move(d));
		loader.RegisterFunction(std::move(query_info));
	}
	TableFunction fn("servicenow_conversion_failures", {}, FailuresScan, FailuresBind, FailuresInit);
	CreateTableFunctionInfo info(fn);
	FunctionDescription d;
	d.description = "servicenow_conversion_failures(): values that did not parse and were read as NULL, in all scans of this "
	                "connection so far, newest last. Ask in the same connection as the load; the last 10000 are kept.";
	d.examples = {"SELECT column_name, count(*) FROM servicenow_conversion_failures() GROUP BY ALL"};
	d.categories = {"servicenow"};
	info.descriptions.push_back(std::move(d));
	loader.RegisterFunction(std::move(info));
}

void HintFirstPage(FunctionData &bind_data, idx_t rows) {
	auto bind = dynamic_cast<ScanBind *>(&bind_data);
	if (bind) {
		bind->first_page = rows;
	}
}

bool StructColumnOf(const FunctionData &bind_data, idx_t column, bool lists) {
	auto bind = dynamic_cast<const ScanBind *>(&bind_data);
	return bind && column < bind->schema.columns.size() && IsStruct(bind->schema.columns[column].kind) &&
	       (lists || bind->schema.columns[column].kind != SnKind::LIST);
}

ScanSource ExactSource(const FunctionData &bind_data) {
	ScanSource out;
	auto bind = dynamic_cast<const ScanBind *>(&bind_data);
	if (bind && bind->pushdown && bind->optional_query.empty()) {
		out.schema = &bind->schema;
		out.creds = &bind->creds;
		out.catalog = duckdb_compat::Str(bind->entry->ParentCatalog().GetName());
		out.query = bind->Within(bind->pushed_query);
	}
	return out;
}

bool HintTopRows(FunctionData &bind_data, idx_t column, bool descending, idx_t rows) {
	auto bind = dynamic_cast<ScanBind *>(&bind_data);
	if (!bind || !bind->pushdown || column >= bind->schema.columns.size() || rows == 0 || rows > kMaxTopRows ||
	    UrlEncode(bind->Within(bind->pushed_query)).size() > kMaxQueryBytes || !bind->optional_query.empty()) {
		return false;
	}
	auto &c = bind->schema.columns[column];
	if (c.kind != SnKind::INTEGER && c.kind != SnKind::BIGINT && c.kind != SnKind::TIMESTAMP) { // comparisons are exact
		return false;
	}
	bind->top = column;
	bind->top_desc = descending;
	bind->top_rows = rows;
	return true;
}

namespace {
optional_ptr<TableCatalogEntry> TableEntryOf(optional_ptr<const FunctionData> bind) {
	return bind ? bind->Cast<ScanBind>().entry : nullptr;
}
//! The callback takes its input by value on 1.5 and by reference on 2.0.
template <class FN>
struct BindInfoThunk;
template <class ARG>
struct BindInfoThunk<BindInfo (*)(ARG)> {
	static BindInfo Call(ARG input) {
		return duckdb_compat::MakeTableBindInfo(*duckdb_compat::GetBindData(input)->template Cast<ScanBind>().entry);
	}
};
} // namespace

namespace {
//! A scan's identity (table, pushed filters) lives in its bind data, which DuckDB does not serialize. It
//! compares and copies plans by serializing them: this exception is how it learns not to merge two scans
//! or copy one (1.5 merged different scans into one without it).
template <class FN>
struct NoSerialize;
template <class FUNCTION>
struct NoSerialize<void (*)(Serializer &, const optional_ptr<FunctionData>, FUNCTION)> {
	static void Call(Serializer &, const optional_ptr<FunctionData>, FUNCTION) {
		throw NotImplementedException("a ServiceNow scan cannot be serialized");
	}
};
template <class FUNCTION>
struct NoSerialize<unique_ptr<FunctionData> (*)(Deserializer &, FUNCTION)> {
	static unique_ptr<FunctionData> Call(Deserializer &, FUNCTION) {
		throw NotImplementedException("a ServiceNow scan cannot be deserialized");
	}
};
} // namespace

void ForbidSerialization(TableFunction &fn) {
	fn.serialize = NoSerialize<table_function_serialize_t>::Call;
	fn.deserialize = NoSerialize<table_function_deserialize_t>::Call;
	fn.verify_serialization = false;
}

TableFunction ScanFunction() {
	TableFunction fn("servicenow_scan", {}, Scan, nullptr, InitGlobal, InitLocal);
	fn.get_bind_info = BindInfoThunk<table_function_get_bind_info_t>::Call; // without it DuckDB refuses UPDATE/DELETE ("base table") before we can
	duckdb_compat::SetTableEntryGetter(fn, TableEntryOf);
	ForbidSerialization(fn);
	fn.projection_pushdown = true;
	fn.pushdown_complex_filter = PushdownComplexFilter;
	fn.cardinality = Cardinality;
	fn.to_string = ToString;
	return fn;
}

} // namespace servicenow
} // namespace duckdb
