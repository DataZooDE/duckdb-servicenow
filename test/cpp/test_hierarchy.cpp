#include <catch2/catch_test_macros.hpp>
#include "sn_hierarchy.hpp"

using namespace duckdb::servicenow;
using Row = std::map<std::string, std::string>;

static Row Server() {
	return {{"sys_id", "s"}, {"name", "cmdb_ci_server"}, {"super_class", "c"}, {"super_class.name", "cmdb_ci"},
	        {"super_class.super_class", "b"}, {"super_class.super_class.name", "cmdb"},
	        {"super_class.super_class.super_class", ""}, {"super_class.super_class.super_class.name", ""}};
}

TEST_CASE("one row carries a whole ancestor chain", "[hierarchy]") {
	auto f = Hierarchy::Fields(2);
	CHECK(f == "name,super_class,super_class.name,super_class.super_class,super_class.super_class.name,"
	           "super_class.super_class.super_class");
	Hierarchy h;
	h.Add(Server());
	std::string missing;
	CHECK(h.Chain("cmdb_ci_server", missing) == std::vector<std::string> {"cmdb", "cmdb_ci", "cmdb_ci_server"});
	CHECK(missing.empty());
	CHECK(h.Chain("cmdb_ci", missing) == std::vector<std::string> {"cmdb", "cmdb_ci"}); // known without asking again
}

TEST_CASE("a parent id without a name is a hidden parent, never the root", "[hierarchy]") {
	auto r = Server();
	r["super_class.super_class.name"] = "";
	Hierarchy h;
	h.Add(r);
	std::string missing;
	h.Chain("cmdb_ci_server", missing);
	CHECK(missing == "b");
}

TEST_CASE("a chain deeper than one request asks for the rest", "[hierarchy]") {
	Row r = {{"sys_id", "1"}, {"name", "a"}, {"super_class", "2"}, {"super_class.name", "b"}, {"super_class.super_class", "3"}};
	Hierarchy h;
	h.Add(r);
	std::string missing;
	h.Chain("a", missing);
	CHECK(missing == "3");
	h.Add(Row {{"sys_id", "3"}, {"name", "c"}, {"super_class", ""}});
	CHECK(h.Chain("a", missing) == std::vector<std::string> {"c", "b", "a"});
	CHECK(missing.empty());
}

TEST_CASE("rows with the parent only (a plain listing) still work; a cycle ends", "[hierarchy]") {
	Hierarchy h;
	h.Add(Row {{"sys_id", "1"}, {"name", "a"}, {"super_class", "2"}});
	h.Add(Row {{"sys_id", "2"}, {"name", "b"}, {"super_class", "1"}});
	std::string missing;
	CHECK(h.Chain("a", missing).size() <= 64);
	CHECK(h.Chain("unknown", missing).empty());
}
