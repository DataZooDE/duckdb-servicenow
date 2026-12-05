#include "sn_encoded_query.hpp"

#include <cctype>
#include <initializer_list>

namespace duckdb {
namespace servicenow {

namespace {

bool StartsWith(const std::string &s, const char *prefix) {
	return s.rfind(prefix, 0) == 0;
}

//! The terms between single '^'; "^^" stands for a '^' in a value.
std::vector<std::string> Terms(const std::string &encoded) {
	std::vector<std::string> out(1);
	for (size_t i = 0; i < encoded.size(); i++) {
		if (encoded[i] != '^') {
			out.back() += encoded[i];
		} else if (i + 1 < encoded.size() && encoded[i + 1] == '^') {
			out.back() += encoded[i++];
		} else {
			out.emplace_back();
		}
	}
	return out;
}

bool IsName(char c) {
	return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '.';
}

bool IsUpper(char c) {
	return std::isupper(static_cast<unsigned char>(c));
}

std::string SkipSpace(const std::string &s, size_t from = 0) {
	const auto i = s.find_first_not_of(" \t\r\n", from);
	return i == std::string::npos ? "" : s.substr(i);
}

bool StartsWithAny(const std::string &s, std::initializer_list<const char *> prefixes) {
	for (auto p : prefixes) {
		if (StartsWith(s, p)) {
			return true;
		}
	}
	return false;
}

//! Operators that an instance applied when asked (2026-12-05); it ignores a condition with any other.
bool StartsWithWordOperator(const std::string &s) {
	return StartsWithAny(s, {"IN", "NOT IN", "LIKE", "NOT LIKE", "CONTAINS", "STARTSWITH", "ENDSWITH", "ISEMPTY", "ISNOTEMPTY", "EMPTYSTRING",
	                         "ANYTHING", "BETWEEN", "SAMEAS", "NSAMEAS", "GT_FIELD", "LT_FIELD", "GT_OR_EQUALS_FIELD", "LT_OR_EQUALS_FIELD",
	                         "DYNAMIC", "ON", "NOTON", "RELATIVE", "DATEPART", "MORETHAN", "LESSTHAN", "VALCHANGES", "CHANGESFROM", "CHANGESTO",
	                         "MATCH_PAT", "MATCH_RGX"});
}

bool StartsWithSymbol(const std::string &s) {
	// "<>1" would be read as less than ">1", "==1" as equal to "=1"
	return StartsWithAny(s, {"=", "!=", "<", ">"}) && !StartsWithAny(s, {"<>", "=="});
}

QueryField Condition(const std::string &t, const std::string &term) {
	size_t lower = 0, name = 0;
	while (name < t.size() && IsName(t[name])) {
		lower = lower == name && !IsUpper(t[name]) ? name + 1 : lower;
		name++;
	}
	auto after = SkipSpace(t, lower);
	if (lower > 0 && (StartsWithWordOperator(after) || StartsWithSymbol(after))) {
		return {t.substr(0, lower), term, true};
	}
	if (name > 0 && StartsWithSymbol(SkipSpace(t, name))) { // "Priority=1": not the name of a field
		return {t.substr(0, name), term, true};
	}
	for (size_t i = 1; lower == 0 && i < name; i++) { // "PriorityIN1,2"
		if (StartsWithWordOperator(t.substr(i))) {
			return {t.substr(0, i), term, true};
		}
	}
	return {t.substr(0, lower > 0 ? lower : name), term, false};
}

} // namespace

std::vector<QueryField> QueryFields(const std::string &encoded) {
	std::vector<QueryField> out;
	std::string block_end; // inside a block about other tables
	for (auto &raw : Terms(encoded)) {
		auto t = SkipSpace(raw);
		if (!block_end.empty()) {
			block_end = StartsWith(t, block_end.c_str()) ? "" : block_end;
			continue;
		}
		if (StartsWithAny(t, {"OR", "NQ"}) && !StartsWith(t, "ORDERBY")) {
			t = SkipSpace(t, 2);
		}
		if (t.empty() || t == "EQ" || StartsWithAny(t, {"123TEXTQUERY321", "JOIN"})) {
			continue;
		}
		if (StartsWithAny(t, {"RLQUERY", "SUBQUERY"})) {
			block_end = StartsWith(t, "R") ? "ENDRLQUERY" : "ENDSUBQUERY";
			continue;
		}
		const auto term = raw.substr(raw.size() - SkipSpace(raw).size());
		bool order = false;
		for (auto prefix : {"ORDERBYDESC", "ORDERBY", "GROUPBY"}) {
			if (StartsWith(t, prefix)) {
				t = SkipSpace(t, std::string(prefix).size());
				size_t end = 0;
				while (end < t.size() && IsName(t[end])) {
					end++;
				}
				out.push_back({t.substr(0, end), term, end > 0});
				order = true;
				break;
			}
		}
		if (!order) {
			out.push_back(Condition(StartsWith(t, "GOTO") ? t.substr(4) : t, term));
		}
	}
	return out;
}

std::vector<std::string> QueryGroups(const std::string &encoded) {
	std::vector<std::vector<std::string>> groups(1);
	std::string block_end; // inside a block about other tables
	size_t start = 0;
	for (size_t i = 0; i <= encoded.size(); i++) {
		if (i < encoded.size() && encoded[i] == '^' && i + 1 < encoded.size() && encoded[i + 1] == '^') {
			i++; // a '^' in a value
			continue;
		}
		if (i < encoded.size() && encoded[i] != '^') {
			continue;
		}
		auto term = encoded.substr(start, i - start); // as written
		start = i + 1;
		const auto text = SkipSpace(term);
		if (!block_end.empty()) {
			block_end = StartsWith(text, block_end.c_str()) ? "" : block_end;
		} else if (StartsWith(text, "NQ")) {
			if (groups.size() > 1 || !groups[0].empty()) { // NQ before the first condition joins nothing
				groups.emplace_back();
			}
			term = text.substr(2);
		} else if (StartsWithAny(text, {"RLQUERY", "SUBQUERY"})) {
			block_end = StartsWith(text, "R") ? "ENDRLQUERY" : "ENDSUBQUERY";
		}
		groups.back().push_back(term);
	}
	std::vector<std::string> out;
	for (auto &terms : groups) {
		std::string g;
		for (size_t t = 0; t < terms.size(); t++) {
			g += (t ? "^" : "") + terms[t];
		}
		out.push_back(g);
	}
	return out;
}

std::string AndEachGroup(const std::string &encoded, const std::string &conditions) {
	if (encoded.empty() || conditions.empty()) {
		return encoded + conditions;
	}
	std::string out;
	for (auto &group : QueryGroups(encoded)) {
		auto g = group; // without a final EQ, which ends a query: what follows it would be ignored
		if (SkipSpace(g) == "EQ") {
			g.clear();
		} else if (g.size() > 3 && g.compare(g.size() - 2, 2, "EQ") == 0) {
			size_t carets = 0; // "^^" is a '^' in a value
			while (carets < g.size() - 2 && g[g.size() - 3 - carets] == '^') {
				carets++;
			}
			if (carets % 2 == 1) {
				g.resize(g.size() - 3);
			}
		}
		out += (out.empty() ? "" : "^NQ") + (g.empty() ? conditions : g + "^" + conditions);
	}
	return out;
}

} // namespace servicenow
} // namespace duckdb
