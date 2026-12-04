#include <catch2/catch_test_macros.hpp>
#include "sn_page_size.hpp"
#include "sn_url.hpp"

using namespace duckdb::servicenow;

TEST_CASE("the page size follows the number of cells", "[page]") {
	CHECK(PageSizeFor(1, 0) == 10000);  // sys_id only, e.g. count(*)
	CHECK(PageSizeFor(4, 0) == 5000);
	CHECK(PageSizeFor(20, 0) == 1000);
	CHECK(PageSizeFor(22, 0) == 909);
	CHECK(PageSizeFor(20, 20) == 500);  // display values cost about as much again
	CHECK(PageSizeFor(500, 0) == 200);
	CHECK(PageSizeFor(0, 0) == 10000);
	for (uint64_t f = 1; f < 400; f++) {
		CHECK(PageSizeFor(f + 1, 0) <= PageSizeFor(f, 0));
		CHECK(PageSizeFor(f, f) <= PageSizeFor(f, 0));
	}
}

TEST_CASE("a page that was too heavy is halved, down to a floor", "[page]") {
	CHECK(SmallerPage(5000) == 2500);
	CHECK(SmallerPage(101) == 50);
	CHECK(SmallerPage(60) == 50);
	CHECK(SmallerPage(50) == 0); // give up
	CHECK(SmallerPage(10) == 0);
}

TEST_CASE("field lists are sent with plain commas", "[url]") {
	CHECK(QueryString({{"sysparm_query", "aINb,c"}, {"sysparm_fields", "a,b.c"}}) == "sysparm_query=aINb%2Cc&sysparm_fields=a,b.c");
}
