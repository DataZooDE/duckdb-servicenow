#include <catch2/catch_test_macros.hpp>
#include "sn_pushdown.hpp"

using namespace duckdb::servicenow;

static TableSchema Schema() {
	TableSchema s;
	s.name = "incident";
	auto col = [&](const char *name, SnKind kind, const char *type) {
		ColumnSpec c;
		c.name = name;
		c.kind = kind;
		c.internal_type = type;
		s.columns.push_back(c);
	};
	col("sys_id", SnKind::VARCHAR, "GUID");
	col("short_description", SnKind::VARCHAR, "string");
	col("priority", SnKind::CHOICE, "integer");
	col("risk", SnKind::CHOICE, "string");
	col("caller_id", SnKind::REFERENCE, "reference");
	s.columns.back().reference = "sys_user";
	col("parent", SnKind::REFERENCE, "reference");
	s.columns.back().reference = "task";
	col("document", SnKind::REFERENCE, "document_id");
	s.columns.back().reference = "sys_user";
	col("watch_list", SnKind::LIST, "glide_list");
	col("sys_mod_count", SnKind::INTEGER, "integer");
	col("cost", SnKind::DOUBLE, "decimal");
	col("active", SnKind::BOOLEAN, "boolean");
	col("opened_at", SnKind::TIMESTAMP, "glide_date_time");
	col("business_duration", SnKind::INTERVAL, "glide_duration");
	col("price", SnKind::CURRENCY, "currency");
	return s;
}

static Pred P(PredOp op, const char *column, std::vector<std::string> values, Member m = Member::NONE) {
	Pred p;
	p.op = op;
	p.column = column;
	p.values = std::move(values);
	p.member = m;
	return p;
}

static Pred Group(PredOp op, std::vector<Pred> children) {
	Pred p;
	p.op = op;
	p.children = std::move(children);
	return p;
}

static std::string DisplayOf(const std::string &table) {
	return table == "sys_user" ? "name" : ""; // "": not known, or not plain text
}

static void Check(const Pred &p, Pushed pushed, const std::string &query, bool optional = false) {
	auto t = Translate(p, Schema(), DisplayOf);
	INFO(query);
	REQUIRE(t.pushed == pushed);
	REQUIRE(t.query == query);
	REQUIRE(t.optional == optional);
}

TEST_CASE("numbers, booleans and date-times compare exactly", "[pushdown]") {
	Check(P(PredOp::EQ, "sys_mod_count", {"3"}), Pushed::EXACT, "sys_mod_count=3");
	Check(P(PredOp::LT, "sys_mod_count", {"3"}), Pushed::EXACT, "sys_mod_count<3");
	Check(P(PredOp::LE, "sys_mod_count", {"3"}), Pushed::EXACT, "sys_mod_count<=3");
	Check(P(PredOp::GT, "opened_at", {"2026-01-02 00:00:00"}), Pushed::EXACT, "opened_at>2026-01-02 00:00:00");
	Check(P(PredOp::GE, "opened_at", {"2026-01-02 00:00:00"}), Pushed::EXACT, "opened_at>=2026-01-02 00:00:00");
	Check(P(PredOp::EQ, "active", {"true"}), Pushed::EXACT, "active=true");
	Check(P(PredOp::IN, "sys_mod_count", {"1", "2"}), Pushed::EXACT, "sys_mod_countIN1,2");
	// != may or may not keep empty values on an instance: DuckDB re-checks
	Check(P(PredOp::NE, "sys_mod_count", {"3"}), Pushed::SUPERSET, "sys_mod_count!=3");
	Check(P(PredOp::EQ, "cost", {"1.5"}), Pushed::SUPERSET, "cost=1.5");
}

TEST_CASE("strings: the instance compares case-insensitively (A-9)", "[pushdown]") {
	Check(P(PredOp::EQ, "short_description", {"Password reset"}), Pushed::SUPERSET,
	      "short_description=Password reset");
	Check(P(PredOp::IN, "short_description", {"a", "b"}), Pushed::SUPERSET, "short_descriptionINa,b");
	Check(P(PredOp::STARTSWITH, "short_description", {"VPN"}), Pushed::SUPERSET, "short_descriptionSTARTSWITHVPN");
	Check(P(PredOp::ENDSWITH, "short_description", {"down"}), Pushed::SUPERSET, "short_descriptionENDSWITHdown");
	Check(P(PredOp::CONTAINS, "short_description", {"PLC"}), Pushed::SUPERSET, "short_descriptionLIKEPLC");
	// would drop rows that differ only in case, or treat '' and NULL alike (A-10)
	Check(P(PredOp::NE, "short_description", {"x"}), Pushed::REFUSED, "");
	Check(P(PredOp::NOT_IN, "short_description", {"x"}), Pushed::REFUSED, "");
	Check(P(PredOp::LT, "short_description", {"x"}), Pushed::REFUSED, "");
	Check(P(PredOp::IS_NOT_NULL, "short_description", {}), Pushed::REFUSED, "");
	Check(P(PredOp::IS_NULL, "short_description", {}), Pushed::SUPERSET, "short_descriptionISEMPTY");
}

TEST_CASE("reference and choice members", "[pushdown]") {
	Check(P(PredOp::EQ, "caller_id", {"bdd640fb06671ad11c80317fa3b1799d"}, Member::VALUE), Pushed::SUPERSET,
	      "caller_id=bdd640fb06671ad11c80317fa3b1799d");
	Check(P(PredOp::IN, "risk", {"low", "high"}, Member::VALUE), Pushed::SUPERSET, "riskINlow,high");
	Check(P(PredOp::IS_NULL, "caller_id", {}), Pushed::SUPERSET, "caller_idISEMPTY");
	Check(P(PredOp::IS_NOT_NULL, "caller_id", {}), Pushed::SUPERSET, "caller_idISNOTEMPTY");
	Check(P(PredOp::EQ, "caller_id", {"x"}, Member::LINK), Pushed::REFUSED, "");
	Check(P(PredOp::LT, "priority", {"2"}, Member::VALUE), Pushed::REFUSED, "");
	// x.value IS [NOT] NULL is x IS [NOT] NULL: a struct is NULL exactly when its value is empty (the optimizer writes the one
	// as the other so that no display value is fetched)
	Check(P(PredOp::IS_NULL, "caller_id", {}, Member::VALUE), Pushed::SUPERSET, "caller_idISEMPTY");
	Check(P(PredOp::IS_NOT_NULL, "priority", {}, Member::VALUE), Pushed::SUPERSET, "priorityISNOTEMPTY");
	Check(P(PredOp::EQ, "watch_list", {"x"}, Member::VALUE), Pushed::REFUSED, "");
	Check(P(PredOp::EQ, "caller_id", {"x"}), Pushed::REFUSED, ""); // whole struct
}

TEST_CASE("a dropdown stored as an integer compares exactly", "[pushdown]") {
	Check(P(PredOp::EQ, "priority", {"1"}, Member::VALUE), Pushed::EXACT, "priority=1");
	Check(P(PredOp::EQ, "priority", {"0"}, Member::VALUE), Pushed::EXACT, "priority=0");
	Check(P(PredOp::EQ, "priority", {"-5"}, Member::VALUE), Pushed::EXACT, "priority=-5");
	Check(P(PredOp::IN, "priority", {"1", "2147483647"}, Member::VALUE), Pushed::EXACT, "priorityIN1,2147483647");
	// other ways to write a number: the instance compares numbers, SQL compares the text
	for (auto v : {"01", "+1", "-0", "1.0", "1 ", "2147483648", "99999999999999999999", "x"}) {
		INFO(v);
		CHECK(Translate(P(PredOp::EQ, "priority", {v}, Member::VALUE), Schema()).pushed == Pushed::SUPERSET);
		CHECK(Translate(P(PredOp::IN, "priority", {"1", v}, Member::VALUE), Schema()).pushed == Pushed::SUPERSET);
	}
	Check(P(PredOp::EQ, "risk", {"1"}, Member::VALUE), Pushed::SUPERSET, "risk=1");
}

TEST_CASE("the display value of a reference is a field of the referenced table", "[pushdown]") {
	Check(P(PredOp::EQ, "caller_id", {"Anna Schmidt"}, Member::DISPLAY), Pushed::SUPERSET, "caller_id.name=Anna Schmidt", true);
	Check(P(PredOp::IN, "caller_id", {"A", "B"}, Member::DISPLAY), Pushed::SUPERSET, "caller_id.nameINA,B", true);
	Check(P(PredOp::STARTSWITH, "caller_id", {"An"}, Member::DISPLAY), Pushed::SUPERSET, "caller_id.nameSTARTSWITHAn", true);
	Check(P(PredOp::ENDSWITH, "caller_id", {"dt"}, Member::DISPLAY), Pushed::SUPERSET, "caller_id.nameENDSWITHdt", true);
	Check(P(PredOp::CONTAINS, "caller_id", {"na"}, Member::DISPLAY), Pushed::SUPERSET, "caller_id.nameLIKEna", true);
	Check(P(PredOp::EQ, "caller_id", {"a^b"}, Member::DISPLAY), Pushed::REFUSED, "");
	Check(P(PredOp::LT, "caller_id", {"B"}, Member::DISPLAY), Pushed::REFUSED, "");
	Check(P(PredOp::EQ, "parent", {"INC1"}, Member::DISPLAY), Pushed::REFUSED, "");   // display field not known
	Check(P(PredOp::EQ, "document", {"x"}, Member::DISPLAY), Pushed::REFUSED, "");    // its table varies by record
	Check(P(PredOp::EQ, "priority", {"1 - High"}, Member::DISPLAY), Pushed::REFUSED, ""); // a label
	CHECK(Translate(P(PredOp::EQ, "caller_id", {"x"}, Member::DISPLAY), Schema()).pushed == Pushed::REFUSED);
	// in a group the whole group is optional
	auto a = P(PredOp::EQ, "sys_mod_count", {"1"});
	auto d = P(PredOp::EQ, "caller_id", {"A"}, Member::DISPLAY);
	Check(Group(PredOp::OR, {a, d}), Pushed::SUPERSET, "sys_mod_count=1^ORcaller_id.name=A", true);
	Check(Group(PredOp::AND, {a, d}), Pushed::SUPERSET, "sys_mod_count=1^caller_id.name=A", true);
}

TEST_CASE("never pushed: reserved characters, empty values, unsupported types", "[pushdown]") {
	Check(P(PredOp::EQ, "short_description", {"a^b"}), Pushed::REFUSED, "");
	Check(P(PredOp::EQ, "short_description", {"a@b"}), Pushed::REFUSED, "");
	Check(P(PredOp::EQ, "short_description", {"a\nb"}), Pushed::REFUSED, "");
	Check(P(PredOp::EQ, "short_description", {""}), Pushed::REFUSED, "");
	Check(P(PredOp::IN, "short_description", {"a,b", "c"}), Pushed::REFUSED, "");
	Check(P(PredOp::EQ, "business_duration", {"1970-01-01 00:00:01"}), Pushed::REFUSED, "");
	Check(P(PredOp::EQ, "price", {"1"}), Pushed::REFUSED, "");
	Check(P(PredOp::EQ, "no_such_column", {"1"}), Pushed::REFUSED, "");
}

TEST_CASE("AND pushes its translatable side; OR only when every branch is simple", "[pushdown]") {
	auto a = P(PredOp::EQ, "sys_mod_count", {"1"});
	auto b = P(PredOp::EQ, "active", {"true"});
	auto s = P(PredOp::EQ, "short_description", {"x"});
	auto bad = P(PredOp::NE, "short_description", {"x"});
	Check(Group(PredOp::AND, {a, b}), Pushed::EXACT, "sys_mod_count=1^active=true");
	Check(Group(PredOp::AND, {a, s}), Pushed::SUPERSET, "sys_mod_count=1^short_description=x");
	Check(Group(PredOp::AND, {a, bad}), Pushed::SUPERSET, "sys_mod_count=1");
	Check(Group(PredOp::AND, {bad, bad}), Pushed::REFUSED, "");
	Check(Group(PredOp::OR, {a, b}), Pushed::EXACT, "sys_mod_count=1^ORactive=true");
	Check(Group(PredOp::OR, {a, s}), Pushed::SUPERSET, "sys_mod_count=1^ORshort_description=x");
	Check(Group(PredOp::OR, {a, bad}), Pushed::REFUSED, "");
	// an AND inside an OR would need ^NQ, which ends the keyset condition's scope
	Check(Group(PredOp::OR, {a, Group(PredOp::AND, {a, b})}), Pushed::REFUSED, "");
	// an OR inside an AND is fine: a^b^ORc reads a AND (b OR c)
	Check(Group(PredOp::AND, {a, Group(PredOp::OR, {a, b})}), Pushed::EXACT, "sys_mod_count=1^sys_mod_count=1^ORactive=true");
}

TEST_CASE("conjuncts join with ^", "[pushdown]") {
	REQUIRE(JoinConjuncts({}).empty());
	REQUIRE(JoinConjuncts({{Pushed::EXACT, "a=1"}, {Pushed::REFUSED, ""}, {Pushed::SUPERSET, "b=2"}}) == "a=1^b=2");
}

TEST_CASE("literals the instance would interpret are never sent", "[pushdown][security]") {
	auto s = Schema();
	for (auto &v : {"javascript:gs.getUserID()", "JavaScript:gs.sleep(1)", " javascript:x", "NULL", "null"}) {
		INFO(v);
		CHECK(Translate(P(PredOp::EQ, "short_description", {v}), s).pushed == Pushed::REFUSED);
		CHECK(Translate(P(PredOp::IN, "short_description", {"ok", v}), s).pushed == Pushed::REFUSED);
		CHECK(Translate(P(PredOp::STARTSWITH, "short_description", {v}), s).pushed == Pushed::REFUSED);
		CHECK(Translate(P(PredOp::EQ, "caller_id", {v}, Member::VALUE), s).pushed == Pushed::REFUSED);
	}
	CHECK(Translate(P(PredOp::EQ, "short_description", {"nullable"}), s).pushed == Pushed::SUPERSET);
}

TEST_CASE("an AND that lost a conjunct is never claimed", "[pushdown]") {
	auto s = Schema();
	auto p = Group(PredOp::AND, {P(PredOp::EQ, "sys_mod_count", {"1"})});
	CHECK(Translate(p, s).pushed == Pushed::EXACT);
	p.partial = true;
	CHECK(Translate(p, s).pushed == Pushed::SUPERSET);
	CHECK(Translate(Group(PredOp::AND, {p, P(PredOp::EQ, "active", {"true"})}), s).pushed == Pushed::SUPERSET);
}

TEST_CASE("what no contract test has proven is re-checked or not sent", "[pushdown]") {
	auto s = Schema();
	CHECK(Translate(P(PredOp::EQ, "active", {"true"}), s).pushed == Pushed::EXACT);
	CHECK(Translate(P(PredOp::EQ, "active", {"false"}), s).pushed == Pushed::SUPERSET);
	for (auto &v : {" lead", "trail ", "back\\slash"}) { // matched verbatim by =, LIKE (contract A-11)
		CHECK(Translate(P(PredOp::EQ, "short_description", {v}), s).pushed == Pushed::SUPERSET);
	}
	CHECK(Translate(P(PredOp::IN, "short_description", {"trail ", "back\\slash"}), s).pushed == Pushed::SUPERSET);
	CHECK(Translate(P(PredOp::IN, "short_description", {"a", " lead"}), s).pushed == Pushed::REFUSED); // IN drops the space
	CHECK(Translate(P(PredOp::EQ, "short_description", {"100%_a"}), s).pushed == Pushed::SUPERSET);
}
