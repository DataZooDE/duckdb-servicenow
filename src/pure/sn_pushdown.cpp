#include "sn_pushdown.hpp"

#include <algorithm>
#include <cctype>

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
	// Unproven on a real instance (contract A-11): it may trim edge spaces or read a backslash as an escape,
	// and then return fewer rows than it should.
	if (v.front() == ' ' || v.back() == ' ' || v.find('\\') != std::string::npos) {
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
		if (p.member == Member::NONE) {
			return p.op == PredOp::IS_NULL || p.op == PredOp::IS_NOT_NULL ? Pushed::SUPERSET : Pushed::REFUSED;
		}
		if (p.member != Member::VALUE) {
			return Pushed::REFUSED;
		}
		return p.op == PredOp::EQ || p.op == PredOp::IN ? Pushed::SUPERSET : Pushed::REFUSED;
	default:
		return Pushed::REFUSED;
	}
}

Translation Simple(const Pred &p, const TableSchema &schema) {
	auto c = Find(schema, p.column);
	if (!c) {
		return {};
	}
	auto pushed = Classify(p, *c);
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
	return {pushed, p.column + OpText(p.op) + text};
}

bool IsGroup(const Pred &p) {
	return p.op == PredOp::AND || p.op == PredOp::OR;
}

} // namespace

Translation Translate(const Pred &p, const TableSchema &schema) {
	if (p.op == PredOp::AND) {
		std::vector<Translation> parts;
		Pushed pushed = p.partial ? Pushed::SUPERSET : Pushed::EXACT;
		for (auto &child : p.children) {
			auto t = Translate(child, schema);
			pushed = Weaker(pushed, t.pushed == Pushed::REFUSED ? Pushed::SUPERSET : t.pushed);
			parts.push_back(std::move(t));
		}
		auto query = JoinConjuncts(parts);
		if (query.empty()) {
			return {};
		}
		return {pushed, query};
	}
	if (p.op == PredOp::OR) {
		std::string query;
		Pushed pushed = Pushed::EXACT;
		for (auto &child : p.children) {
			if (IsGroup(child)) {
				return {}; // (a AND b) OR c needs ^NQ, which would end the keyset condition's scope
			}
			auto t = Simple(child, schema);
			if (t.pushed == Pushed::REFUSED) {
				return {};
			}
			pushed = Weaker(pushed, t.pushed);
			query += (query.empty() ? "" : "^OR") + t.query;
		}
		if (query.empty()) {
			return {};
		}
		return {pushed, query};
	}
	return Simple(p, schema);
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
