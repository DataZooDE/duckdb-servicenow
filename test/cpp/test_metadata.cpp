#include <catch2/catch_test_macros.hpp>
#include "sn_metadata.hpp"

using namespace duckdb::servicenow;

static DictRow Row(const char *table, const char *element, const char *type, const char *ref = "",
                   bool display = false, bool read_only = false) {
	DictRow r;
	r.table = table;
	r.element = element;
	r.label = element;
	r.internal_type = type;
	r.reference = ref;
	r.max_length = 40;
	r.display = display;
	r.read_only = read_only;
	return r;
}

static DictRow Choice(DictRow r, const char *choice) {
	r.choice = choice;
	return r;
}

TEST_CASE("the dictionary's choice attribute decides what is a choice field", "[metadata]") {
	auto kind = [](DictRow r) { return BuildTableSchema("task", {"task"}, {r}).columns[0].kind; };
	CHECK(kind(Choice(Row("task", "a", "string"), "")) == SnKind::VARCHAR);
	CHECK(kind(Choice(Row("task", "a", "string"), "0")) == SnKind::VARCHAR);
	CHECK(kind(Choice(Row("task", "a", "string"), "1")) == SnKind::CHOICE);
	CHECK(kind(Choice(Row("task", "a", "string"), "2")) == SnKind::VARCHAR); // suggestions: short_description
	CHECK(kind(Choice(Row("task", "a", "integer"), "3")) == SnKind::CHOICE);
	CHECK(kind(Choice(Row("task", "a", "sys_class_name"), "3")) == SnKind::VARCHAR); // a table name
	CHECK(kind(Choice(Row("task", "a", "reference"), "1")) == SnKind::REFERENCE);
}

TEST_CASE("columns: ancestors first, own fields after, in dictionary order", "[metadata]") {
	std::vector<DictRow> rows = {
	    Row("incident", "caller_id", "reference", "sys_user"),
	    Row("task", "sys_id", "GUID", "", false, true),
	    Row("task", "number", "string", "", true, true),
	    Choice(Row("task", "priority", "integer"), "1"),
	    Choice(Row("incident", "category", "string"), "3"),
	};
	auto s = BuildTableSchema("incident", {"task", "incident"}, rows);
	std::vector<std::string> names;
	for (auto &c : s.columns) {
		names.push_back(c.name);
	}
	REQUIRE(names == std::vector<std::string> {"sys_id", "number", "priority", "caller_id", "category"});
	REQUIRE(s.columns[2].kind == SnKind::CHOICE);
	REQUIRE(s.columns[2].defined_on == "task");
	REQUIRE(s.columns[3].kind == SnKind::REFERENCE);
	REQUIRE(s.columns[3].reference == "sys_user");
	REQUIRE(s.columns[4].kind == SnKind::CHOICE);
	REQUIRE(s.columns[0].read_only);
	REQUIRE(s.display_column == "number");
}

TEST_CASE("rows of tables outside the chain, collection rows and inactive fields are ignored", "[metadata]") {
	auto coll = Row("task", "", "collection");
	auto inactive = Row("task", "old_field", "string");
	inactive.active = false;
	std::vector<DictRow> rows = {Row("task", "sys_id", "GUID"), coll, inactive, Row("problem", "known_error", "boolean")};
	auto s = BuildTableSchema("task", {"task"}, rows);
	REQUIRE(s.columns.size() == 1);
	REQUIRE(s.display_column == "sys_id"); // no display field: sys_id
}

TEST_CASE("a child's dictionary override keeps the parent's position", "[metadata]") {
	auto parent = Row("task", "state", "integer");
	auto child = Row("incident", "state", "integer");
	child.label = "Incident state";
	child.mandatory = true;
	auto s = BuildTableSchema("incident", {"task", "incident"},
	                          {Row("task", "sys_id", "GUID"), parent, Row("incident", "caller_id", "reference", "sys_user"),
	                           Choice(child, "3")});
	REQUIRE(s.columns.size() == 3);
	REQUIRE(s.columns[1].name == "state");
	REQUIRE(s.columns[1].label == "Incident state");
	REQUIRE(s.columns[1].mandatory);
	REQUIRE(s.columns[1].defined_on == "task");
	REQUIRE(s.columns[1].kind == SnKind::CHOICE); // choices on the child count
}

TEST_CASE("INCLUDE globs", "[metadata]") {
	REQUIRE(MatchGlob("incident", "incident"));
	REQUIRE_FALSE(MatchGlob("incident", "incident_task"));
	REQUIRE(MatchGlob("cmdb_ci*", "cmdb_ci"));
	REQUIRE(MatchGlob("cmdb_ci*", "cmdb_ci_server"));
	REQUIRE(MatchGlob("*_task", "incident_task"));
	REQUIRE(MatchGlob("sc_?eq_item", "sc_req_item"));
	REQUIRE_FALSE(MatchGlob("u_*", "sys_user"));
}

TEST_CASE("INCLUDE becomes an encoded query where exact; empty means fetch all and filter locally", "[metadata]") {
	REQUIRE(IncludeQuery({"incident", "cmdb_ci*"}) == "name=incident^ORnameSTARTSWITHcmdb_ci");
	REQUIRE(IncludeQuery({"*_task"}).empty());
	REQUIRE(IncludeQuery({"incident", "sc_?eq_item"}).empty());
	REQUIRE(IncludeQuery({}).empty());
}

TEST_CASE("the field a reference to this table shows", "[metadata]") {
	auto of = [](const std::vector<DictRow> &rows) {
		auto s = BuildTableSchema("t", {"p", "t"}, rows);
		return s.display_column + "/" + DisplayFilterField(s);
	};
	CHECK(of({Row("t", "number", "string", "", true), Row("t", "name", "string")}) == "number/number");
	CHECK(of({Row("t", "name", "string")}) == "name/name"); // nothing marked: sys_user, cmdb_ci
	CHECK(of({Row("t", "other", "string")}) == "sys_id/");
	CHECK(of({Row("t", "name", "translated_text")}) == "name/"); // shown translated, stored otherwise
	CHECK(of({Row("t", "user", "reference", "sys_user", true)}) == "user/");
	CHECK(of({Choice(Row("t", "kind", "string", "", true), "1")}) == "kind/"); // shows a label
	CHECK(of({Row("p", "number", "string", "", true), Row("t", "title", "string", "", true)}) == "title/"); // two
}
