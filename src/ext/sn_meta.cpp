#include "sn_meta.hpp"
#include "sn_paging.hpp"
#include "sn_url.hpp"

#include "yyjson.hpp"

#include <algorithm>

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

constexpr idx_t kPage = 1000;
constexpr size_t kNamesPerRequest = 50;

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

yyjson_doc *ParseResult(const HttpResponse &r, const string &what, yyjson_val *&result) {
	auto doc = yyjson_read(r.body.data(), r.body.size(), 0);
	result = doc ? yyjson_obj_get(yyjson_doc_get_root(doc), "result") : nullptr;
	if (!result) {
		if (doc) {
			yyjson_doc_free(doc);
		}
		throw IOException("ServiceNow: unexpected response to " + what + " (no JSON \"result\")");
	}
	return doc;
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
		                      {"sysparm_exclude_reference_link", "true"},
		                      {"sysparm_no_count", "true"}};
		if (cursor.offset > 0) {
			params.emplace_back("sysparm_offset", std::to_string(cursor.offset));
		}
		auto r = client.Get(path, params);
		yyjson_val *result;
		auto doc = ParseResult(r, "GET " + path, result);
		idx_t n = 0;
		string last;
		size_t idx, max;
		yyjson_val *row;
		yyjson_arr_foreach(result, idx, max, row) {
			std::map<string, string> out;
			size_t fi, fmax;
			yyjson_val *k, *v;
			yyjson_obj_foreach(row, fi, fmax, k, v) {
				out[string(yyjson_get_str(k), yyjson_get_len(k))] = ValueText(v);
			}
			last = out["sys_id"];
			rows.push_back(std::move(out));
			n++;
		}
		yyjson_doc_free(doc);
		if (!cursor.Advance(n, kPage, last, r.Header("link"))) {
			throw IOException("ServiceNow: cannot read all of " + table +
			                  ": its records carry no sys_id to page by (may the user read the sys_id field?)");
		}
	}
	return rows;
}

void MetadataCache::FetchObjects(SnClient &client, const string &query) {
	auto rows = FetchAll(client, "sys_db_object", query, "name,super_class");
	std::lock_guard<std::mutex> guard(lock);
	for (auto &r : rows) {
		by_sys_id[r["sys_id"]] = DbObject {r["name"], r["super_class"]};
		sys_id_by_name[r["name"]] = r["sys_id"];
	}
}

vector<string> MetadataCache::Chain(const string &table) {
	vector<string> chain;
	auto it = sys_id_by_name.find(table);
	if (it == sys_id_by_name.end()) {
		return chain;
	}
	string id = it->second;
	while (!id.empty() && chain.size() < 64) {
		auto obj = by_sys_id.find(id);
		if (obj == by_sys_id.end()) {
			return {}; // an ancestor is missing: caller fetches it
		}
		chain.push_back(obj->second.name);
		id = obj->second.super_sys_id;
	}
	std::reverse(chain.begin(), chain.end());
	return chain;
}

std::map<string, TableSchema> MetadataCache::Load(SnClient &client, const vector<string> &tables) {
	// 1. sys_db_object rows for the tables and their ancestors
	vector<string> wanted;
	{
		std::lock_guard<std::mutex> guard(lock);
		for (auto &t : tables) {
			if (IsValidTableName(t) && !sys_id_by_name.count(t)) {
				wanted.push_back(t);
			}
		}
	}
	for (size_t i = 0; i < wanted.size(); i += kNamesPerRequest) {
		vector<string> part(wanted.begin() + i, wanted.begin() + std::min(wanted.size(), i + kNamesPerRequest));
		FetchObjects(client, "nameIN" + JoinIn(part));
	}
	for (int depth = 0; depth < 64; depth++) {
		vector<string> missing;
		{
			std::lock_guard<std::mutex> guard(lock);
			for (auto &kv : by_sys_id) {
				auto &s = kv.second.super_sys_id;
				if (!s.empty() && !by_sys_id.count(s) &&
				    std::find(missing.begin(), missing.end(), s) == missing.end()) {
					missing.push_back(s);
				}
			}
		}
		if (missing.empty()) {
			break;
		}
		for (size_t i = 0; i < missing.size(); i += kNamesPerRequest) {
			vector<string> part(missing.begin() + i,
			                    missing.begin() + std::min(missing.size(), i + kNamesPerRequest));
			FetchObjects(client, "sys_idIN" + JoinIn(part));
		}
	}
	// 2. chains, and the union of their tables
	std::map<string, vector<string>> chains;
	vector<string> levels;
	{
		std::lock_guard<std::mutex> guard(lock);
		for (auto &t : tables) {
			auto chain = Chain(t);
			if (chain.empty()) {
				continue;
			}
			for (auto &l : chain) {
				if (std::find(levels.begin(), levels.end(), l) == levels.end()) {
					levels.push_back(l);
				}
			}
			chains[t] = std::move(chain);
		}
	}
	// 3. dictionary rows and choice-bearing fields of those tables
	vector<DictRow> dict;
	ChoiceFields choices;
	for (size_t i = 0; i < levels.size(); i += kNamesPerRequest) {
		vector<string> part(levels.begin() + i, levels.begin() + std::min(levels.size(), i + kNamesPerRequest));
		auto rows = FetchAll(client, "sys_dictionary", "nameIN" + JoinIn(part) + "^active=true",
		                     "name,element,column_label,internal_type,reference,max_length,read_only,mandatory,"
		                     "display,active");
		for (auto &r : rows) {
			DictRow d;
			d.table = r["name"];
			d.element = r["element"];
			d.label = r["column_label"];
			d.internal_type = r["internal_type"];
			d.reference = r["reference"];
			d.max_length = std::atoi(r["max_length"].c_str());
			d.read_only = Truthy(r["read_only"]);
			d.mandatory = Truthy(r["mandatory"]);
			d.display = Truthy(r["display"]);
			d.active = r["active"].empty() || Truthy(r["active"]);
			dict.push_back(std::move(d));
		}
		auto choice_rows = FetchAll(client, "sys_choice", "nameIN" + JoinIn(part) + "^inactive=false", "name,element");
		for (auto &r : choice_rows) {
			choices.insert({r["name"], r["element"]});
		}
	}
	// a stable column order within each level: by field name
	std::stable_sort(dict.begin(), dict.end(), [](const DictRow &a, const DictRow &b) {
		return a.element < b.element;
	});
	std::map<string, TableSchema> out;
	for (auto &kv : chains) {
		out[kv.first] = BuildTableSchema(kv.first, kv.second, dict, choices);
	}
	return out;
}

void MetadataCache::Clear() {
	std::lock_guard<std::mutex> guard(lock);
	by_sys_id.clear();
	sys_id_by_name.clear();
}

vector<string> MetadataCache::List(SnClient &client, const vector<string> &include) {
	auto rows = FetchAll(client, "sys_db_object", IncludeQuery(include), "name,super_class");
	vector<string> names;
	std::lock_guard<std::mutex> guard(lock);
	for (auto &r : rows) {
		by_sys_id[r["sys_id"]] = DbObject {r["name"], r["super_class"]};
		sys_id_by_name[r["name"]] = r["sys_id"];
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
