#include "sn_hierarchy.hpp"

#include <algorithm>

namespace duckdb {
namespace servicenow {

std::string Hierarchy::Fields(int levels) {
	std::string out = "name", path = "super_class";
	for (int i = 0; i < levels; i++) {
		out += "," + path + "," + path + ".name";
		path += ".super_class";
	}
	return out + "," + path;
}

void Hierarchy::Add(const std::map<std::string, std::string> &row) {
	auto get = [&](const std::string &key) {
		auto it = row.find(key);
		return it == row.end() ? std::string() : it->second;
	};
	auto id = get("sys_id"), name = get("name"), path = std::string("super_class");
	while (!id.empty() && !name.empty()) {
		auto parent = get(path);
		by_sys_id[id] = Table {name, parent};
		sys_id_by_name[name] = id;
		id = parent;
		name = get(path + ".name");
		path += ".super_class";
		if (!row.count(path)) {
			break; // the row ends here: whether this parent has one itself is unknown
		}
	}
}

std::vector<std::string> Hierarchy::Chain(const std::string &table, std::string &missing) const {
	std::vector<std::string> chain;
	missing.clear();
	auto it = sys_id_by_name.find(table);
	auto id = it == sys_id_by_name.end() ? std::string() : it->second;
	while (!id.empty() && chain.size() < 64) {
		auto obj = by_sys_id.find(id);
		if (obj == by_sys_id.end()) {
			missing = id;
			break;
		}
		chain.push_back(obj->second.name);
		id = obj->second.parent;
	}
	std::reverse(chain.begin(), chain.end());
	return chain;
}

} // namespace servicenow
} // namespace duckdb
