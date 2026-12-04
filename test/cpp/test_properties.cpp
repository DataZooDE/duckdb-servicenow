// Property tests with independent oracles. Fixed seed by default; SN_FUZZ_SEED=<n> reproduces a run,
// SN_FUZZ_SEED=random picks one, SN_FUZZ_ROUNDS scales the effort (nightly).
#include <catch2/catch_test_macros.hpp>
#include "sn_metadata.hpp"
#include "sn_pushdown.hpp"
#include "sn_types.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <functional>
#include <map>
#include <random>

using namespace duckdb::servicenow;

namespace {

unsigned Seed() {
	static const unsigned seed = [] {
		auto env = std::getenv("SN_FUZZ_SEED");
		if (!env) {
			return 20261204u;
		}
		return std::string(env) == "random" ? std::random_device {}() : static_cast<unsigned>(std::strtoul(env, nullptr, 10));
	}();
	return seed;
}

int Rounds(int n) {
	auto env = std::getenv("SN_FUZZ_ROUNDS");
	return env ? n * std::max(1, std::atoi(env)) : n;
}

struct Rng {
	std::mt19937 gen {Seed()};
	int Int(int lo, int hi) {
		return std::uniform_int_distribution<int>(lo, hi)(gen);
	}
	bool Chance(int percent) {
		return Int(1, 100) <= percent;
	}
	template <class T>
	const T &Pick(const std::vector<T> &v) {
		return v[Int(0, static_cast<int>(v.size()) - 1)];
	}
	std::string Text(const std::string &alphabet, int max_len) {
		std::string s;
		for (int n = Int(0, max_len); n > 0; n--) {
			s += alphabet[Int(0, static_cast<int>(alphabet.size()) - 1)];
		}
		return s;
	}
};

bool GlobOracle(const std::string &p, const std::string &n, size_t pi = 0, size_t ni = 0) {
	if (pi == p.size()) {
		return ni == n.size();
	}
	if (p[pi] == '*') {
		return GlobOracle(p, n, pi + 1, ni) || (ni < n.size() && GlobOracle(p, n, pi, ni + 1));
	}
	return ni < n.size() && (p[pi] == '?' || p[pi] == n[ni]) && GlobOracle(p, n, pi + 1, ni + 1);
}

std::string Lower(std::string s) {
	std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
	return s;
}

using Row = std::map<std::string, std::string>; // wire values; "" is empty

bool Numeric(const std::string &c) {
	return c == "num";
}

int Cmp(const std::string &column, const std::string &a, const std::string &b) {
	if (Numeric(column)) {
		int x = std::atoi(a.c_str()), y = std::atoi(b.c_str());
		return x < y ? -1 : x > y;
	}
	return a.compare(b);
}

//! What DuckDB computes: case-sensitive, NULL (empty) never satisfies a comparison.
bool DuckEval(const Pred &p, const Row &r) {
	if (p.op == PredOp::AND || p.op == PredOp::OR) {
		const bool want = p.op == PredOp::OR;
		for (auto &c : p.children) {
			if (DuckEval(c, r) == want) {
				return want;
			}
		}
		return !want;
	}
	auto &v = r.at(p.column);
	if (p.op == PredOp::IS_NULL) {
		return v.empty();
	}
	if (v.empty()) {
		return false;
	}
	auto &lit = p.values.empty() ? v : p.values[0];
	switch (p.op) {
	case PredOp::IS_NOT_NULL:
		return true;
	case PredOp::EQ:
		return Cmp(p.column, v, lit) == 0;
	case PredOp::NE:
		return Cmp(p.column, v, lit) != 0;
	case PredOp::LT:
		return Cmp(p.column, v, lit) < 0;
	case PredOp::LE:
		return Cmp(p.column, v, lit) <= 0;
	case PredOp::GT:
		return Cmp(p.column, v, lit) > 0;
	case PredOp::GE:
		return Cmp(p.column, v, lit) >= 0;
	case PredOp::IN:
		return std::any_of(p.values.begin(), p.values.end(), [&](const std::string &x) { return Cmp(p.column, v, x) == 0; });
	case PredOp::NOT_IN:
		return std::none_of(p.values.begin(), p.values.end(), [&](const std::string &x) { return Cmp(p.column, v, x) == 0; });
	case PredOp::STARTSWITH:
		return v.compare(0, lit.size(), lit) == 0;
	case PredOp::ENDSWITH:
		return v.size() >= lit.size() && v.compare(v.size() - lit.size(), lit.size(), lit) == 0;
	case PredOp::CONTAINS:
		return v.find(lit) != std::string::npos;
	default:
		return false;
	}
}

//! What an instance computes for one encoded-query term: case-insensitive strings, `javascript:` values
//! are evaluated (here: to nothing that matches) and the literal NULL means "is empty".
bool InstanceTerm(const std::string &term, const Row &r) {
	static const std::vector<std::string> ops = {"ISNOTEMPTY", "ISEMPTY", "NOT IN", "STARTSWITH", "ENDSWITH", "LIKE",
	                                             "IN",         "!=",      ">=",     "<=",         "=",        ">",
	                                             "<"};
	size_t n = 0;
	while (n < term.size() && (std::islower(static_cast<unsigned char>(term[n])) || term[n] == '_')) {
		n++;
	}
	auto column = term.substr(0, n);
	for (auto &op : ops) {
		if (term.compare(n, op.size(), op) != 0) {
			continue;
		}
		auto lit = Lower(term.substr(n + op.size()));
		auto v = Lower(r.at(column));
		if (op == "ISEMPTY") {
			return v.empty();
		}
		if (op == "ISNOTEMPTY") {
			return !v.empty();
		}
		std::vector<std::string> lits;
		if (op == "IN" || op == "NOT IN") {
			size_t b = 0;
			while (true) {
				auto e = lit.find(',', b);
				auto item = lit.substr(b, e == std::string::npos ? e : e - b);
				lits.push_back(item.substr(std::min(item.find_first_not_of(' '), item.size()))); // IN drops leading spaces
				if (e == std::string::npos) {
					break;
				}
				b = e + 1;
			}
		} else {
			lits.push_back(lit);
		}
		auto equals = [&](const std::string &l) {
			if (l.compare(0, 11, "javascript:") == 0) {
				return false;
			}
			return l == "null" ? v.empty() : !v.empty() && Cmp(column, v, l) == 0;
		};
		bool any = std::any_of(lits.begin(), lits.end(), equals);
		if (op == "=" || op == "IN") {
			return any;
		}
		if (op == "!=" || op == "NOT IN") {
			return !any;
		}
		if (v.empty() || lit.compare(0, 11, "javascript:") == 0 || lit == "null") {
			return false;
		}
		if (op == "STARTSWITH") {
			return v.compare(0, lit.size(), lit) == 0;
		}
		if (op == "ENDSWITH") {
			return v.size() >= lit.size() && v.compare(v.size() - lit.size(), lit.size(), lit) == 0;
		}
		if (op == "LIKE") {
			return v.find(lit) != std::string::npos;
		}
		int c = Cmp(column, v, lit);
		return op == ">=" ? c >= 0 : op == "<=" ? c <= 0 : op == ">" ? c > 0 : c < 0;
	}
	FAIL("the instance does not know this term: " << term);
	return false;
}

bool InstanceEval(const std::string &query, const Row &r) {
	bool all = true, group = false, first = true;
	size_t b = 0;
	while (b <= query.size()) {
		auto e = query.find('^', b);
		auto term = query.substr(b, e == std::string::npos ? e : e - b);
		if (!first && term.compare(0, 2, "OR") == 0) {
			group = group || InstanceTerm(term.substr(2), r);
		} else {
			all = all && (first || group);
			group = InstanceTerm(term, r);
		}
		first = false;
		if (e == std::string::npos) {
			break;
		}
		b = e + 1;
	}
	return all && group;
}

TableSchema FuzzSchema() {
	TableSchema s;
	s.name = "t";
	for (auto &c : std::vector<std::pair<const char *, SnKind>> {
	         {"str", SnKind::VARCHAR}, {"num", SnKind::INTEGER}, {"ts", SnKind::TIMESTAMP}, {"ref", SnKind::REFERENCE}, {"flag", SnKind::BOOLEAN}}) {
		ColumnSpec spec;
		spec.name = c.first;
		spec.kind = c.second;
		s.columns.push_back(spec);
	}
	return s;
}

const std::map<std::string, std::vector<std::string>> &Values() {
	static const std::map<std::string, std::vector<std::string>> v = {
	    {"str", {"abc", "ABC", "ab", "a,b", "a^b", "a@b", "null", "NULL", "javascript:gs.now()", "JavaScript:x", "x=y", "ORx", "a b", "%", " lead", "tail ", "c:\\\\x"}},
	    {"num", {"-5", "0", "1", "2", "10", "100"}},
	    {"ts", {"2026-03-29 01:30:00", "2026-03-29 02:30:00", "2026-10-25 00:30:00", "1970-01-01 00:00:00"}},
	    {"ref", {"0a", "1b", "2c"}},
	    {"flag", {"true", "false"}}};
	return v;
}

Pred RandomPred(Rng &rng, int depth) {
	Pred p;
	if (depth > 0 && rng.Chance(55)) {
		p.op = rng.Chance(50) ? PredOp::AND : PredOp::OR;
		for (int n = rng.Int(1, 3); n > 0; n--) {
			p.children.push_back(RandomPred(rng, depth - 1));
		}
		return p;
	}
	static const std::vector<std::string> columns = {"str", "str", "num", "ts", "ref", "flag"};
	static const std::vector<PredOp> ops = {PredOp::EQ,      PredOp::NE,          PredOp::LT,         PredOp::LE,       PredOp::GT,
	                                        PredOp::GE,      PredOp::IN,          PredOp::NOT_IN,     PredOp::IS_NULL,  PredOp::IS_NOT_NULL,
	                                        PredOp::STARTSWITH, PredOp::ENDSWITH, PredOp::CONTAINS};
	p.column = rng.Pick(columns);
	p.op = rng.Pick(ops);
	const bool nullary = p.op == PredOp::IS_NULL || p.op == PredOp::IS_NOT_NULL;
	p.member = p.column == "ref" && !nullary ? Member::VALUE : Member::NONE;
	int n = nullary ? 0 : p.op == PredOp::IN || p.op == PredOp::NOT_IN ? rng.Int(1, 4) : 1;
	for (; n > 0; n--) {
		p.values.push_back(rng.Pick(Values().at(p.column)));
	}
	return p;
}

std::string Show(const Pred &p) {
	if (p.op == PredOp::AND || p.op == PredOp::OR) {
		std::string s = p.op == PredOp::AND ? "AND(" : "OR(";
		for (auto &c : p.children) {
			s += Show(c) + " ";
		}
		return s + ")";
	}
	std::string s = p.column + " op" + std::to_string(static_cast<int>(p.op));
	for (auto &v : p.values) {
		s += " '" + v + "'";
	}
	return s;
}

bool HasAndBelowOr(const Pred &p, bool in_or = false) {
	if (p.op == PredOp::AND && in_or) {
		return true;
	}
	return std::any_of(p.children.begin(), p.children.end(),
	                   [&](const Pred &c) { return HasAndBelowOr(c, in_or || p.op == PredOp::OR); });
}

} // namespace

TEST_CASE("property: pushed predicates keep every row DuckDB keeps", "[property][pushdown]") {
	Rng rng;
	INFO("SN_FUZZ_SEED=" << Seed());
	const auto schema = FuzzSchema();
	std::vector<Row> rows;
	for (int i = 0; i < 300; i++) {
		Row r;
		for (auto &kv : Values()) {
			r[kv.first] = rng.Chance(20) ? "" : rng.Pick(kv.second);
		}
		rows.push_back(r);
	}
	int exact = 0, superset = 0;
	for (int i = 0; i < Rounds(20000); i++) {
		auto p = RandomPred(rng, 3);
		auto t = Translate(p, schema);
		INFO("predicate " << Show(p) << " -> '" << t.query << "'");
		if (t.pushed == Pushed::REFUSED) {
			REQUIRE(t.query.empty());
			continue;
		}
		REQUIRE_FALSE(t.query.empty());
		REQUIRE(t.query.find('@') == std::string::npos);
		REQUIRE(t.query.find("^NQ") == std::string::npos);
		if (p.op == PredOp::OR) {
			REQUIRE_FALSE(HasAndBelowOr(p));
		}
		(t.pushed == Pushed::EXACT ? exact : superset)++;
		for (auto &r : rows) {
			bool duck = DuckEval(p, r), instance = InstanceEval(t.query, r);
			if (duck) {
				REQUIRE(instance); // never lose a row
			} else if (t.pushed == Pushed::EXACT) {
				REQUIRE_FALSE(instance); // a claimed filter is not re-checked
			}
		}
	}
	CHECK(exact > 100);
	CHECK(superset > 100);
}

TEST_CASE("property: MatchGlob agrees with the textbook definition", "[property][metadata]") {
	Rng rng;
	INFO("SN_FUZZ_SEED=" << Seed());
	for (int i = 0; i < Rounds(50000); i++) {
		auto p = rng.Text("ab_*?", 7), n = rng.Text("ab_*", 8);
		INFO("glob '" << p << "' on '" << n << "'");
		REQUIRE(MatchGlob(p, n) == GlobOracle(p, n));
	}
}

TEST_CASE("property: IncludeQuery never loses a table MatchGlob accepts", "[property][metadata]") {
	Rng rng;
	INFO("SN_FUZZ_SEED=" << Seed());
	for (int i = 0; i < Rounds(20000); i++) {
		std::vector<std::string> patterns;
		for (int n = rng.Int(1, 3); n > 0; n--) {
			patterns.push_back(rng.Text("ab_*?^,", 5));
		}
		auto q = IncludeQuery(patterns);
		if (q.empty()) {
			continue; // everything is fetched and filtered locally
		}
		for (int k = 0; k < 10; k++) {
			auto name = rng.Text("ab_", 5);
			if (name.empty()) {
				continue; // a table has a name
			}
			bool wanted = std::any_of(patterns.begin(), patterns.end(), [&](const std::string &p) { return MatchGlob(p, name); });
			INFO("query '" << q << "' name '" << name << "'");
			if (wanted) {
				REQUIRE(InstanceEval(q, Row {{"name", name}}));
			}
		}
	}
}

TEST_CASE("property: date-time decoders accept exactly the valid wire values", "[property][types]") {
	Rng rng;
	INFO("SN_FUZZ_SEED=" << Seed());
	char buf[64];
	for (int i = 0; i < Rounds(20000); i++) {
		std::tm tm {};
		int y = rng.Int(1970, 2099), mo = rng.Int(0, 13), d = rng.Int(0, 32), h = rng.Int(0, 25), mi = rng.Int(0, 61), s = rng.Int(0, 61);
		std::snprintf(buf, sizeof buf, "%04d-%02d-%02d %02d:%02d:%02d", y, mo, d, h, mi, s);
		tm.tm_year = y - 1900, tm.tm_mon = mo - 1, tm.tm_mday = d, tm.tm_hour = h, tm.tm_min = mi, tm.tm_sec = s;
		auto norm = tm;
		auto t = timegm(&norm);
		bool valid = norm.tm_year == tm.tm_year && norm.tm_mon == tm.tm_mon && norm.tm_mday == tm.tm_mday &&
		             norm.tm_hour == tm.tm_hour && norm.tm_min == tm.tm_min && norm.tm_sec == tm.tm_sec;
		int64_t us = 0, secs = 0;
		int32_t days = 0;
		INFO(buf);
		REQUIRE(ParseGlideDateTime(buf, us) == valid);
		REQUIRE(ParseGlideDuration(buf, secs) == valid);
		if (valid) {
			REQUIRE(us == static_cast<int64_t>(t) * 1000000);
			REQUIRE(ParseGlideDate(std::string(buf, 10), days));
			REQUIRE(days == t / 86400);
		}
	}
}

TEST_CASE("property: decoders survive arbitrary bytes", "[property][types]") {
	Rng rng;
	INFO("SN_FUZZ_SEED=" << Seed());
	const std::string alphabet = std::string("0123456789-: .;,+eEtruefalsXUR", 30) + '\0' + "\xC3\xBC\xFF\n";
	for (int i = 0; i < Rounds(100000); i++) {
		auto s = rng.Text(alphabet, 22);
		int64_t a = 0;
		int32_t b = 0;
		bool c = false;
		Currency cur;
		ParseGlideDateTime(s, a);
		ParseGlideDate(s, b);
		ParseGlideTime(s, a);
		ParseGlideDuration(s, a);
		ParseBoolean(s, c);
		if (ParseCurrency(s, cur)) {
			REQUIRE(cur.amount.find_first_of("0123456789") != std::string::npos);
			REQUIRE(cur.amount.find_first_not_of("0123456789.+-") == std::string::npos);
		}
		for (auto &part : SplitGlideList(s)) {
			REQUIRE_FALSE(part.empty());
			REQUIRE(part.find(',') == std::string::npos);
		}
	}
}
