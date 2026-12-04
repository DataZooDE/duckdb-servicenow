#include "sn_metadata.hpp"

#include <algorithm>

namespace duckdb {
namespace servicenow {

bool operator==(const ColumnSpec &a, const ColumnSpec &b) {
	return a.name == b.name && a.label == b.label && a.internal_type == b.internal_type && a.reference == b.reference &&
	       a.defined_on == b.defined_on && a.max_length == b.max_length && a.read_only == b.read_only &&
	       a.mandatory == b.mandatory && a.display == b.display && a.has_choices == b.has_choices && a.kind == b.kind;
}

bool operator==(const TableSchema &a, const TableSchema &b) {
	return a.name == b.name && a.chain == b.chain && a.columns == b.columns && a.display_column == b.display_column;
}

TableSchema BuildTableSchema(const std::string &table, const std::vector<std::string> &chain,
                             const std::vector<DictRow> &rows, const ChoiceFields &choice_fields) {
	TableSchema s;
	s.name = table;
	s.chain = chain;
	for (auto &level : chain) {
		for (auto &r : rows) {
			if (r.table != level || r.element.empty() || !r.active) {
				continue;
			}
			auto it = std::find_if(s.columns.begin(), s.columns.end(),
			                       [&](const ColumnSpec &c) { return c.name == r.element; });
			ColumnSpec *col;
			if (it == s.columns.end()) {
				s.columns.emplace_back();
				col = &s.columns.back();
				col->name = r.element;
				col->defined_on = level;
			} else {
				col = &*it; // a child override keeps the ancestor's position and defined_on
			}
			col->label = r.label;
			if (!r.internal_type.empty()) {
				col->internal_type = r.internal_type;
			}
			if (!r.reference.empty()) {
				col->reference = r.reference;
			}
			col->max_length = r.max_length;
			col->read_only = r.read_only;
			col->mandatory = r.mandatory;
			col->display = r.display;
		}
	}
	for (auto &c : s.columns) {
		for (auto &level : chain) {
			if (choice_fields.count({level, c.name})) {
				c.has_choices = true;
			}
		}
		c.kind = KindOf(c.internal_type, c.has_choices);
	}
	for (auto &c : s.columns) {
		if (c.display) {
			s.display_column = c.name;
		}
	}
	if (s.display_column.empty()) {
		s.display_column = "sys_id";
	}
	return s;
}

bool MatchGlob(const std::string &p, const std::string &n) {
	size_t pi = 0, ni = 0, star = std::string::npos, mark = 0;
	while (ni < n.size()) {
		if (pi < p.size() && p[pi] == '*') {
			star = pi++;
			mark = ni;
		} else if (pi < p.size() && (p[pi] == '?' || p[pi] == n[ni])) {
			pi++;
			ni++;
		} else if (star != std::string::npos) {
			pi = star + 1;
			ni = ++mark;
		} else {
			return false;
		}
	}
	while (pi < p.size() && p[pi] == '*') {
		pi++;
	}
	return pi == p.size();
}

std::string IncludeQuery(const std::vector<std::string> &patterns) {
	std::string out;
	for (auto &p : patterns) {
		auto wild = p.find_first_of("*?");
		std::string term;
		if (wild == std::string::npos) {
			term = "name=" + p;
		} else if (wild == p.size() - 1 && p.back() == '*' && wild > 0) {
			term = "nameSTARTSWITH" + p.substr(0, wild);
		} else {
			return "";
		}
		if (term.find_first_of("^@,") != std::string::npos) {
			return "";
		}
		out += (out.empty() ? "" : "^OR") + term;
	}
	return out;
}

} // namespace servicenow
} // namespace duckdb
