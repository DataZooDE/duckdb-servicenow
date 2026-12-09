#include "sn_internal.hpp"

#include "sn_encoded_query.hpp"
#include "sn_scan.hpp"
#include "sn_url.hpp"

namespace duckdb {
namespace servicenow {

std::set<string> Present(Internal &sql, const string &from, const vector<string> &ids, const string &query, bool *read_once) {
	std::set<string> out;
	const size_t groups = query.empty() ? 1 : MaxValue<size_t>(1, QueryGroups(query).size());
	const size_t per_id = UrlEncode("," + string(32, 'f')).size() * groups;
	const size_t fixed = UrlEncode(query).size() + (UrlEncode("^sys_idIN").size() + 8) * groups + 64; // and ORDERBY, keys
	if (fixed + per_id > kMaxQueryBytes) {
		if (read_once) {
			*read_once = true;
		}
		std::set<string> wanted(ids.begin(), ids.end());
		for (auto &id : Strings(sql.Run("SELECT sys_id FROM " + from))) {
			if (wanted.count(id)) {
				out.insert(id);
			}
		}
		return out;
	}
	const size_t step = MinValue<size_t>(100, (kMaxQueryBytes - fixed) / per_id);
	for (size_t i = 0; i < ids.size(); i += step) {
		vector<string> chunk(ids.begin() + i, ids.begin() + MinValue<size_t>(ids.size(), i + step));
		for (auto &id : Strings(sql.Run("SELECT sys_id FROM " + from + " WHERE sys_id IN (" + InList(chunk) + ")"))) {
			out.insert(id);
		}
	}
	return out;
}

std::set<string> Strings(const std::vector<std::vector<Value>> &rows) {
	std::set<string> out;
	for (auto &r : rows) {
		out.insert(r[0].ToString());
	}
	return out;
}

} // namespace servicenow
} // namespace duckdb
