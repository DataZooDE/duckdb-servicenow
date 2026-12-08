#include "sn_pushdown.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <stdexcept>
#include <string>

namespace duckdb {
namespace servicenow {

namespace {

const ColumnSpec *Find(const TableSchema &schema, const std::string &name) {
	for (auto &c : schema.columns) {
		if (c.name == name) {
			return &c;
		}
	}
	return nullptr;
}

//! A literal goes into an encoded query verbatim (there is no escaping, A-11). The instance evaluates
//! "javascript:..." as a script and reads "NULL" as "is empty": neither may come from a SQL string.
bool SafeLiteral(const std::string &v, bool in_list) {
	if (v.empty()) {
		return false;
	}
	std::string low = v;
	std::transform(low.begin(), low.end(), low.begin(), [](unsigned char c) { return std::tolower(c); });
	if (low == "null" || low.find("javascript:") != std::string::npos) {
		return false;
	}
	// Other characters are matched verbatim, but IN drops a leading space (contract A-11).
	if (in_list && v.front() == ' ') {
		return false;
	}
	return v.find_first_of(in_list ? "^@,\r\n" : "^@\r\n") == std::string::npos;
}

Pushed Weaker(Pushed a, Pushed b) {
	return std::min(a, b);
}

const char *OpText(PredOp op) {
	switch (op) {
	case PredOp::EQ:
		return "=";
	case PredOp::NE:
		return "!=";
	case PredOp::LT:
		return "<";
	case PredOp::LE:
		return "<=";
	case PredOp::GT:
		return ">";
	case PredOp::GE:
		return ">=";
	case PredOp::IN:
		return "IN";
	case PredOp::NOT_IN:
		return "NOT IN";
	case PredOp::IS_NULL:
		return "ISEMPTY";
	case PredOp::IS_NOT_NULL:
		return "ISNOTEMPTY";
	case PredOp::STARTSWITH:
		return "STARTSWITH";
	case PredOp::ENDSWITH:
		return "ENDSWITH";
	case PredOp::CONTAINS:
		return "LIKE";
	default:
		return "";
	}
}

//! An int32 as it stands in a cell: no sign, zero or space too many.
bool IsCanonicalInt(const std::string &v) {
	try {
		return v.size() <= 11 && std::to_string(std::stoll(v)) == v && std::stoll(v) >= INT32_MIN && std::stoll(v) <= INT32_MAX;
	} catch (std::exception &) {
		return false;
	}
}

//! How a simple predicate on a column of this kind is pushed.
Pushed Classify(const Pred &p, const ColumnSpec &c) {
	// DATE: no contract test has run against an instance yet, so DuckDB re-checks it.
	const bool exact_ordered = c.kind == SnKind::INTEGER || c.kind == SnKind::BIGINT || c.kind == SnKind::TIMESTAMP;
	switch (c.kind) {
	case SnKind::INTEGER:
	case SnKind::BIGINT:
	case SnKind::DOUBLE:
	case SnKind::TIMESTAMP:
	case SnKind::DATE:
	case SnKind::TIME:
		if (p.member != Member::NONE) {
			return Pushed::REFUSED;
		}
		switch (p.op) {
		case PredOp::EQ:
		case PredOp::LT:
		case PredOp::LE:
		case PredOp::GT:
		case PredOp::GE:
		case PredOp::IN:
			return exact_ordered ? Pushed::EXACT : Pushed::SUPERSET;
		case PredOp::NE:
		case PredOp::IS_NULL:
			return Pushed::SUPERSET; // empty values may also match on the instance
		default:
			return Pushed::REFUSED;
		}
	case SnKind::BOOLEAN:
		if (p.member != Member::NONE) {
			return Pushed::REFUSED;
		}
		if (p.op != PredOp::EQ) {
			return Pushed::REFUSED;
		}
		// an instance may read an empty value as false
		return p.values == std::vector<std::string> {"true"} ? Pushed::EXACT : Pushed::SUPERSET;
	case SnKind::VARCHAR:
		if (p.member != Member::NONE) {
			return Pushed::REFUSED;
		}
		switch (p.op) {
		case PredOp::EQ:
		case PredOp::IN:
		case PredOp::STARTSWITH:
		case PredOp::ENDSWITH:
		case PredOp::CONTAINS:
		case PredOp::IS_NULL:
			return Pushed::SUPERSET; // case-insensitive on the instance (A-9)
		default:
			return Pushed::REFUSED;
		}
	case SnKind::REFERENCE:
	case SnKind::CHOICE:
		if (p.member == Member::NONE || (p.member == Member::VALUE && (p.op == PredOp::IS_NULL || p.op == PredOp::IS_NOT_NULL))) {
			// x.value IS [NOT] NULL is x IS [NOT] NULL: a struct is NULL exactly when its value is empty
			return p.op == PredOp::IS_NULL || p.op == PredOp::IS_NOT_NULL ? Pushed::SUPERSET : Pushed::REFUSED;
		}
		if (p.member != Member::VALUE) {
			return Pushed::REFUSED;
		}
		if (p.op != PredOp::EQ && p.op != PredOp::IN) {
			return Pushed::REFUSED;
		}
		return c.kind == SnKind::CHOICE && c.internal_type == "integer" &&
		               std::all_of(p.values.begin(), p.values.end(), IsCanonicalInt)
		           ? Pushed::EXACT
		           : Pushed::SUPERSET;
	default:
		return Pushed::REFUSED;
	}
}

Translation Simple(const Pred &p, const TableSchema &schema, const DisplayFieldOf &display_of) {
	auto c = Find(schema, p.column);
	if (!c) {
		return {};
	}
	auto field = p.column;
	const bool display = c->kind == SnKind::REFERENCE && p.member == Member::DISPLAY;
	Pushed pushed;
	if (display) { // compare the referenced record's display field: a text like any other
		auto shown = c->internal_type == "reference" && !c->reference.empty() && display_of ? display_of(c->reference) : "";
		field += "." + shown;
		Pred text = p;
		text.member = Member::NONE;
		pushed = shown.empty() || p.op == PredOp::IS_NULL ? Pushed::REFUSED : Classify(text, ColumnSpec());
	} else {
		pushed = Classify(p, *c);
	}
	if (pushed == Pushed::REFUSED) {
		return {};
	}
	const bool list = p.op == PredOp::IN || p.op == PredOp::NOT_IN;
	const bool nullary = p.op == PredOp::IS_NULL || p.op == PredOp::IS_NOT_NULL;
	if (nullary != p.values.empty() || (!list && !nullary && p.values.size() != 1)) {
		return {};
	}
	std::string text;
	for (auto &v : p.values) {
		if (!SafeLiteral(v, list)) {
			return {};
		}
		text += (text.empty() ? "" : ",") + v;
	}
	return {pushed, field + OpText(p.op) + text, display};
}

bool IsGroup(const Pred &p) {
	return p.op == PredOp::AND || p.op == PredOp::OR;
}

} // namespace

bool SafeQueryLiteral(const std::string &v) {
	return SafeLiteral(v, false);
}

Translation Translate(const Pred &p, const TableSchema &schema, const DisplayFieldOf &display_of) {
	if (p.op == PredOp::AND) {
		std::vector<Translation> parts;
		Pushed pushed = p.partial ? Pushed::SUPERSET : Pushed::EXACT;
		bool optional = false;
		for (auto &child : p.children) {
			auto t = Translate(child, schema, display_of);
			pushed = Weaker(pushed, t.pushed == Pushed::REFUSED ? Pushed::SUPERSET : t.pushed);
			optional = optional || t.optional;
			parts.push_back(std::move(t));
		}
		auto query = JoinConjuncts(parts);
		if (query.empty()) {
			return {};
		}
		return {pushed, query, optional};
	}
	if (p.op == PredOp::OR) {
		std::string query;
		Pushed pushed = Pushed::EXACT;
		bool optional = false;
		for (auto &child : p.children) {
			if (IsGroup(child)) {
				return {}; // (a AND b) OR c needs ^NQ, which would end the keyset condition's scope
			}
			auto t = Simple(child, schema, display_of);
			if (t.pushed == Pushed::REFUSED) {
				return {};
			}
			pushed = Weaker(pushed, t.pushed);
			optional = optional || t.optional;
			query += (query.empty() ? "" : "^OR") + t.query;
		}
		if (query.empty()) {
			return {};
		}
		return {pushed, query, optional};
	}
	return Simple(p, schema, display_of);
}

std::string JoinConjuncts(const std::vector<Translation> &parts) {
	std::string out;
	for (auto &t : parts) {
		if (t.pushed != Pushed::REFUSED && !t.query.empty()) {
			out += (out.empty() ? "" : "^") + t.query;
		}
	}
	return out;
}

} // namespace servicenow
} // namespace duckdb
