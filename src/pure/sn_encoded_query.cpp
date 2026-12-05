#include "sn_encoded_query.hpp"

#include <cctype>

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

bool IsSymbol(char c) {
	return c == '=' || c == '!' || c == '<' || c == '>';
}

} // namespace

std::vector<QueryField> QueryFields(const std::string &encoded) {
	std::vector<QueryField> out;
	for (auto &term : Terms(encoded)) {
		std::string t = term;
		for (auto prefix : {"OR", "NQ"}) {
			if (StartsWith(t, prefix) && !StartsWith(t, "ORDERBY")) {
				t = t.substr(2);
				break;
			}
		}
		bool order = false;
		for (auto prefix : {"ORDERBYDESC", "ORDERBY", "GROUPBY"}) {
			if (StartsWith(t, prefix)) {
				t = t.substr(std::string(prefix).size());
				order = true;
				break;
			}
		}
		if (StartsWith(t, "GOTO")) {
			t = t.substr(4);
		}
		bool other = t.empty() || t == "EQ";
		for (auto prefix : {"123TEXTQUERY321", "RLQUERY", "ENDRLQUERY", "JOIN", "SUBQUERY", "ENDSUBQUERY"}) {
			other = other || StartsWith(t, prefix);
		}
		if (other) {
			continue;
		}
		// field names are lower case, word operators upper case
		size_t end = 0;
		while (end < t.size() && IsName(t[end]) && !std::isupper(static_cast<unsigned char>(t[end]))) {
			end++;
		}
		size_t any_case = end;
		while (any_case < t.size() && IsName(t[any_case])) {
			any_case++;
		}
		const bool word = end > 0 && end < t.size() && std::isupper(static_cast<unsigned char>(t[end]));
		const bool symbol = any_case < t.size() && IsSymbol(t[any_case]);
		if (end == 0 && any_case > 0 && (symbol || order)) { // "Priority=1"
			end = any_case;
		}
		if (end == 0) {
			continue;
		}
		out.push_back({t.substr(0, end), order || word || (end < t.size() && IsSymbol(t[end]))});
	}
	return out;
}

} // namespace servicenow
} // namespace duckdb
