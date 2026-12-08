#include "sn_meta.hpp"
#include "sn_paging.hpp"
#include "sn_result.hpp"

#include <exception>
#include <iterator>
#include <thread>
#include "sn_url.hpp"

#include "yyjson.hpp"

#include <algorithm>
#include <set>

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace servicenow {

LogicalType LogicalTypeOf(SnKind kind) {
	auto ref = [](const LogicalType &t) {
		child_list_t<LogicalType> c = {{"value", t}, {"display", t}, {"link", t}};
		return LogicalType::STRUCT(std::move(c));
	};
	switch (kind) {
	case SnKind::BOOLEAN:
		return LogicalType::BOOLEAN;
	case SnKind::INTEGER:
		return LogicalType::INTEGER;
	case SnKind::BIGINT:
		return LogicalType::BIGINT;
	case SnKind::DOUBLE:
		return LogicalType::DOUBLE;
	case SnKind::CURRENCY: {
		child_list_t<LogicalType> c = {{"amount", LogicalType::DECIMAL(20, 4)}, {"currency", LogicalType::VARCHAR}};
		return LogicalType::STRUCT(std::move(c));
	}
	case SnKind::TIMESTAMP:
		return LogicalType::TIMESTAMP_TZ;
	case SnKind::DATE:
		return LogicalType::DATE;
	case SnKind::TIME:
		return LogicalType::TIME;
	case SnKind::INTERVAL:
		return LogicalType::INTERVAL;
	case SnKind::REFERENCE:
	case SnKind::CHOICE:
		return ref(LogicalType::VARCHAR);
	case SnKind::LIST:
		return ref(LogicalType::LIST(LogicalType::VARCHAR));
	case SnKind::VARCHAR:
	default:
		return LogicalType::VARCHAR;
	}
}

namespace {

constexpr idx_t kPage = 10000;
constexpr size_t kNamesPerRequest = 50;
constexpr int kAncestorLevels = 7; // a deeper chain takes another request

string ValueText(yyjson_val *v) {
	if (!v) {
		return "";
	}
	if (yyjson_is_str(v)) {
		return string(yyjson_get_str(v), yyjson_get_len(v));
	}
	if (yyjson_is_obj(v)) { // reference without sysparm_exclude_reference_link: {link, value}
		return ValueText(yyjson_obj_get(v, "value"));
	}
	if (yyjson_is_bool(v)) {
		return yyjson_get_bool(v) ? "true" : "false";
	}
	if (yyjson_is_num(v)) {
		return std::to_string(yyjson_get_num(v));
	}
	return "";
}

bool Truthy(const string &s) {
	return s == "true" || s == "1";
}

string JoinIn(const vector<string> &names) {
	string out;
	for (auto &n : names) {
		out += (out.empty() ? "" : ",") + n;
	}
	return out;
}

} // namespace

vector<std::map<string, string>> FetchAll(SnClient &client, const string &table, const string &query,
                                          const string &fields) {
	vector<std::map<string, string>> rows;
	PageCursor cursor;
	bool counted = true; // the first page: usually it proves the end; further pages carry their raw size instead
	const string path = TablePath(table);
	while (!cursor.done) {
		string q = query;
		if (!cursor.last_sys_id.empty()) {
			q += (q.empty() ? "" : "^") + string("sys_id>") + cursor.last_sys_id;
		}
		q += (q.empty() ? "" : "^") + string("ORDERBYsys_id");
		QueryParams params = {{"sysparm_query", q},
		                      {"sysparm_fields", fields + ",sys_id"},
		                      {"sysparm_limit", std::to_string(kPage)},
		                      {"sysparm_display_value", "false"},
		                      {"sysparm_exclude_reference_link", "true"}};
		if (!counted) {
			params.emplace_back("sysparm_no_count", "true");
		}
		if (cursor.offset > 0) {
			params.emplace_back("sysparm_offset", std::to_string(cursor.offset));
		}
		ResultDoc page;
		auto r = GetRows(client, path, params, page);
		string last;
		for (auto row : page.rows) {
			std::map<string, string> out;
			size_t fi, fmax;
			yyjson_val *k, *v;
			yyjson_obj_foreach(row, fi, fmax, k, v) {
				out[string(yyjson_get_str(k), yyjson_get_len(k))] = ValueText(v);
			}
			last = out["sys_id"];
			rows.push_back(std::move(out));
		}
		CheckStep(cursor.Advance(page.rows.size(), kPage, last, r.Header("link"), ParseCount(r.Header("x-total-count")), counted),
		          table);
		counted = false;
	}
	return rows;
}

void CheckStep(PageStep step, const string &table) {
	if (step == PageStep::NO_SYS_ID) {
		throw IOException("ServiceNow: cannot read all of " + table +
		                  ": its records carry no sys_id to page by (may the user read the sys_id field?)");
	}
	if (step == PageStep::NO_PROGRESS) {
		throw IOException("ServiceNow: cannot read all of " + table +
		                  ": the instance returned the same page twice, so it ignores the condition on sys_id");
	}
}

std::map<string, MetadataCache::Loaded> MetadataCache::Load(SnClient &client, const vector<string> &tables,
                                                            int64_t max_age_s, bool fresh) {
	const auto now = std::chrono::steady_clock::now();
	const auto oldest = now - std::chrono::seconds(max_age_s);
	Hierarchy h;
	auto since = now;
	uint64_t started;
	{
		std::lock_guard<std::mutex> guard(lock);
		started = generation;
		if (!fresh && hierarchy_since > oldest) {
			h = cached;
			since = hierarchy_since;
		}
	}
	const bool from_cache = since != now;
	auto fetch = [&](const string &key, const vector<string> &values) {
		const auto known = h.by_sys_id.size();
		for (size_t i = 0; i < values.size(); i += kNamesPerRequest) {
			vector<string> part(values.begin() + i, values.begin() + std::min(values.size(), i + kNamesPerRequest));
			for (auto &row : FetchAll(client, "sys_db_object", key + "IN" + JoinIn(part), Hierarchy::Fields(kAncestorLevels))) {
				h.Add(row);
			}
		}
		return h.by_sys_id.size() > known;
	};
	// 1. the tables with their ancestors; more requests only for deeper or partly hidden chains
	vector<string> wanted;
	for (auto &t : tables) {
		if (IsValidTableName(t) && !h.sys_id_by_name.count(t)) {
			wanted.push_back(t);
		}
	}
	fetch("name", wanted);
	std::map<string, vector<string>> chains;
	while (true) {
		std::set<string> missing;
		chains.clear();
		string hidden;
		for (auto &t : tables) {
			string m;
			auto chain = h.Chain(t, m);
			if (!m.empty()) {
				missing.insert(m);
				hidden = t;
			} else if (!chain.empty()) {
				chains[t] = std::move(chain);
			}
		}
		if (missing.empty()) {
			break;
		}
		if (!fetch("sys_id", vector<string>(missing.begin(), missing.end()))) {
			throw PermissionException("ServiceNow table '" + hidden + "' extends a table this user cannot read. "
			                          "Grant read access to sys_db_object (all rows) and sys_dictionary");
		}
	}
	// 2. dictionary rows of the levels not known yet; `choice` says which fields are dropdowns
	std::map<string, shared_ptr<const Level>> dict;
	vector<string> todo;
	{
		std::lock_guard<std::mutex> guard(lock);
		for (auto &kv : chains) {
			for (auto &l : kv.second) {
				if (dict.count(l) || std::find(todo.begin(), todo.end(), l) != todo.end()) {
					continue;
				}
				auto it = levels.find(l);
				if (!fresh && generation == started && it != levels.end() && it->second->loaded > oldest) {
					dict[l] = it->second;
				} else {
					todo.push_back(l);
				}
			}
		}
	}
	for (size_t i = 0; i < todo.size(); i += kNamesPerRequest) {
		vector<string> part(todo.begin() + i, todo.begin() + std::min(todo.size(), i + kNamesPerRequest));
		std::map<string, shared_ptr<Level>> read;
		for (auto &l : part) {
			read[l] = make_shared_ptr<Level>(); // also a table without fields of its own is known then
			read[l]->loaded = now;
		}
		for (auto &r : FetchAll(client, "sys_dictionary", "nameIN" + JoinIn(part) + "^active=true",
		                        "name,element,column_label,internal_type,reference,max_length,read_only,mandatory,"
		                        "display,active,choice")) {
			DictRow d;
			d.table = r["name"];
			d.element = r["element"];
			d.label = r["column_label"];
			d.internal_type = r["internal_type"];
			d.reference = r["reference"];
			d.choice = r["choice"];
			d.max_length = std::atoi(r["max_length"].c_str());
			d.read_only = Truthy(r["read_only"]);
			d.mandatory = Truthy(r["mandatory"]);
			d.display = Truthy(r["display"]);
			d.active = r["active"].empty() || Truthy(r["active"]);
			auto level = read.find(StringUtil::Lower(d.table));
			if (level != read.end()) {
				level->second->rows.push_back(std::move(d));
			}
		}
		for (auto &l : part) { // a stable column order within each level: by field name
			auto &rows = read[l]->rows;
			std::stable_sort(rows.begin(), rows.end(), [](const DictRow &a, const DictRow &b) { return a.element < b.element; });
			dict[l] = read[l];
		}
	}
	std::map<string, Loaded> out;
	for (auto &kv : chains) {
		vector<DictRow> rows;
		auto oldest_part = since;
		for (auto &l : kv.second) {
			auto &level = *dict[l];
			rows.insert(rows.end(), level.rows.begin(), level.rows.end());
			oldest_part = std::min(oldest_part, level.loaded);
		}
		out[kv.first] = Loaded {BuildTableSchema(kv.first, kv.second, rows), oldest_part};
	}
	std::lock_guard<std::mutex> guard(lock);
	if (generation == started) {
		if (from_cache) {
			for (auto &kv : h.by_sys_id) {
				cached.by_sys_id[kv.first] = kv.second;
			}
			for (auto &kv : h.sys_id_by_name) {
				cached.sys_id_by_name[kv.first] = kv.second;
			}
		} else {
			cached = std::move(h);
			hierarchy_since = now;
		}
		for (auto &l : todo) {
			levels[l] = dict[l];
		}
	}
	return out;
}

uint64_t MetadataCache::Generation() {
	std::lock_guard<std::mutex> guard(lock);
	return generation;
}

void MetadataCache::Clear(const string &table, const std::vector<string> &chain_p) {
	std::lock_guard<std::mutex> guard(lock);
	auto chain = chain_p;
	if (!table.empty() && chain.empty()) { // the caller has not loaded it: the hierarchy may know its ancestors
		string missing;
		chain = cached.Chain(table, missing);
	}
	cached = Hierarchy(); // one request to read again, and a changed super class must show
	hierarchy_since = std::chrono::steady_clock::time_point();
	generation++;
	if (table.empty()) {
		levels.clear();
		all_cleared = generation;
	} else {
		if (chain.empty()) { // its ancestors are not known here: every level may hold its inherited rows
			levels.clear();
		}
		for (auto &t : chain) { // the rows it inherits, too: a field added to 'task' belongs to 'problem'
			levels.erase(t);
		}
		levels.erase(table);
		cleared[table] = generation;
	}
}

uint64_t MetadataCache::LastClear(const std::vector<string> &chain) {
	std::lock_guard<std::mutex> guard(lock);
	auto last = all_cleared;
	for (auto &t : chain) {
		auto it = cleared.find(t);
		if (it != cleared.end()) {
			last = MaxValue(last, it->second);
		}
	}
	return last;
}

vector<string> MetadataCache::List(SnClient &client, const vector<string> &include, bool parallel) {
	const auto now = std::chrono::steady_clock::now();
	uint64_t started;
	{
		std::lock_guard<std::mutex> guard(lock);
		started = generation;
	}
	vector<std::map<string, string>> rows;
	if (include.empty() && parallel) {
		// every name: two halves of the sys_ids at once, which split every value exactly (1.4 s instead of 2.3 s for about
		// 6,700 names, measured; the instance spends its time per row)
		auto other = client.Sibling();
		vector<std::map<string, string>> high;
		std::exception_ptr failed;
		std::thread second([&] {
			try {
				high = FetchAll(other, "sys_db_object", "sys_id>=8", "name,super_class");
			} catch (...) {
				failed = std::current_exception();
			}
		});
		try {
			rows = FetchAll(client, "sys_db_object", "sys_id<8", "name,super_class");
		} catch (...) {
			second.join();
			throw;
		}
		second.join();
		if (failed) {
			std::rethrow_exception(failed);
		}
		rows.insert(rows.end(), std::make_move_iterator(high.begin()), std::make_move_iterator(high.end()));
	} else {
		rows = FetchAll(client, "sys_db_object", IncludeQuery(include), "name,super_class");
	}
	{
		std::lock_guard<std::mutex> guard(lock);
		if (generation == started) {
			if (cached.by_sys_id.empty()) {
				hierarchy_since = now;
			}
			for (auto &r : rows) {
				cached.Add(r);
			}
		}
	}
	vector<string> names;
	for (auto &r : rows) {
		bool keep = include.empty();
		for (auto &p : include) {
			keep = keep || MatchGlob(p, r["name"]);
		}
		if (keep && !r["name"].empty()) {
			names.push_back(r["name"]);
		}
	}
	std::sort(names.begin(), names.end());
	return names;
}

} // namespace servicenow
} // namespace duckdb
