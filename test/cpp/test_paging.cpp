#include <catch2/catch_test_macros.hpp>
#include "sn_paging.hpp"

using namespace duckdb::servicenow;

static const std::string kNext = "<https://x/api/now/table/t?sysparm_limit=100&sysparm_offset=0>;rel=\"first\","
                                 "<https://x/api/now/table/t?sysparm_query=a%2Cb&sysparm_offset=100&sysparm_limit=100>;rel=\"next\","
                                 "<https://x/api/now/table/t?sysparm_offset=900>;rel=\"last\"";
static const std::string kLast = "<https://x/api/now/table/t?sysparm_offset=0>;rel=\"first\",<https://x/t?sysparm_offset=900>;rel=\"last\"";

TEST_CASE("NextOffset reads the next link only", "[paging]") {
	CHECK(NextOffset(kNext) == 100);
	CHECK(NextOffset(kLast) == -1);
	CHECK(NextOffset("") == -1);
	CHECK(NextOffset("<https://x?sysparm_offset=7>; rel=\"next\"") == 7);
	CHECK(NextOffset("<https://x?sysparm_offset=>;rel=\"next\"") == -1);
	CHECK(NextOffset("<https://x?sysparm_offset=99999999999999999999>;rel=\"next\"") == -1);
	CHECK(NextOffset("garbage rel=\"next\"") == -1);
}

TEST_CASE("a full page always continues", "[paging]") {
	PageCursor c;
	CHECK(PageStep::OK == c.Advance(100, 100, "aa", kLast));
	CHECK_FALSE(c.done);
	CHECK(c.last_sys_id == "aa");
}

TEST_CASE("a short page ends the scan only when the instance names no next page", "[paging]") {
	PageCursor capped;
	capped.Advance(100, 1000, "aa", kNext);
	CHECK_FALSE(capped.done);
	PageCursor last;
	last.Advance(5, 1000, "aa", kLast);
	CHECK(last.done);
	PageCursor silent; // no Link header: only an empty page proves the end
	silent.Advance(5, 1000, "aa", "");
	CHECK_FALSE(silent.done);
	silent.Advance(0, 1000, "", "");
	CHECK(silent.done);
}

TEST_CASE("pages whose rows are all hidden are stepped over, then keyset paging resumes", "[paging]") {
	PageCursor c;
	c.last_sys_id = "aa";
	CHECK(PageStep::OK == c.Advance(0, 100, "", kNext));
	CHECK_FALSE(c.done);
	CHECK(c.offset == 100);
	CHECK(c.last_sys_id == "aa");
	CHECK(PageStep::OK == c.Advance(0, 100, "", "<https://x?sysparm_offset=200>;rel=\"next\""));
	CHECK(c.offset == 200);
	CHECK(PageStep::OK == c.Advance(3, 100, "bb", kNext));
	CHECK(c.offset == 0);
	CHECK(c.last_sys_id == "bb");
}

TEST_CASE("a next link that does not move forward cannot loop forever", "[paging]") {
	PageCursor c;
	c.offset = 100;
	c.Advance(0, 100, "", kNext);
	CHECK(c.done);
}

TEST_CASE("rows without a sys_id cannot be continued", "[paging]") {
	PageCursor c;
	CHECK(c.Advance(100, 100, "", kNext) == PageStep::NO_SYS_ID);
	PageCursor last;
	CHECK(PageStep::OK == last.Advance(5, 100, "", kLast));
	CHECK(last.done);
}

TEST_CASE("an instance that ignores the keyset condition is an error, not an endless scan", "[paging]") {
	PageCursor c;
	CHECK(c.Advance(100, 100, "aa", kNext) == PageStep::OK);
	CHECK(c.Advance(100, 100, "aa", kNext) == PageStep::NO_PROGRESS);
}

TEST_CASE("without a count the raw row count decides (what a real instance sends)", "[paging]") {
	PageCursor c;
	// 5 of 5 raw rows hidden: step over them
	CHECK(c.Advance(0, 5, "", "", 5) == PageStep::OK);
	CHECK_FALSE(c.done);
	CHECK(c.offset == 5);
	// a capped or last raw page, still all hidden
	CHECK(c.Advance(0, 5, "", "", 2) == PageStep::OK);
	CHECK(c.offset == 7);
	CHECK_FALSE(c.done);
	CHECK(c.Advance(1, 5, "aa", "", 4) == PageStep::OK);
	CHECK(c.offset == 0);
	CHECK(c.last_sys_id == "aa");
	CHECK_FALSE(c.done); // short: an instance may cap the limit
	CHECK(c.Advance(0, 5, "", "", 0) == PageStep::OK);
	CHECK(c.done);
}

TEST_CASE("with a count X-Total-Count is the total of the query, not this page", "[paging]") {
	const bool counted = true;
	PageCursor all; // everything fits: no Link header, no second request
	CHECK(all.Advance(91, 1000, "zz", "", 91, counted) == PageStep::OK);
	CHECK(all.done);
	PageCursor hidden; // 10 of 91 rows hidden, or the instance capped the limit and a gateway dropped Link: ask again
	hidden.Advance(81, 1000, "zz", "", 91, counted);
	CHECK_FALSE(hidden.done);
	CHECK(hidden.last_sys_id == "zz");
	PageCursor nothing_seen; // all rows of this page hidden, position unknown: the caller goes on without a count
	nothing_seen.Advance(0, 1000, "", "", 500, counted);
	CHECK_FALSE(nothing_seen.done);
	CHECK(nothing_seen.offset == 0);
	PageCursor capped; // the instance returned less than asked: Link names the next page
	capped.Advance(100, 1000, "aa", kNext, 2000, counted);
	CHECK_FALSE(capped.done);
	CHECK(capped.last_sys_id == "aa");
	PageCursor odd; // more rows than fit, but no Link: do not trust it
	odd.Advance(1000, 1000, "aa", "", 2000, counted);
	CHECK_FALSE(odd.done);
	PageCursor all_hidden; // the total must not be taken for the rows of this page
	all_hidden.Advance(0, 100, "", kNext, 2000, counted);
	CHECK(all_hidden.offset == 100);
	PageCursor none;
	none.Advance(0, 100, "", "", 0, counted);
	CHECK(none.done);
	PageCursor unknown; // no header at all: an empty page ends it, as without a count
	unknown.Advance(5, 100, "aa", "", -1, counted);
	CHECK_FALSE(unknown.done);
}

TEST_CASE("with the pagination header suppressed, counted pages continue by keyset until the total has arrived", "[paging]") {
	// what every table read sees now: a count, never a Link header
	PageCursor c;
	CHECK(c.Advance(81, 1000, "zz1", "", 91, true) == PageStep::OK); // capped or hidden: 81 of 91 arrived
	CHECK_FALSE(c.done);
	CHECK(c.last_sys_id == "zz1");
	CHECK(c.Advance(10, 1000, "zz2", "", 10, true) == PageStep::OK); // the rest: done without another request
	CHECK(c.done);

	PageCursor e;
	CHECK(e.Advance(5, 1000, "a", "", 6, true) == PageStep::OK);
	CHECK_FALSE(e.done);
	CHECK(e.Advance(0, 1000, "", "", 0, true) == PageStep::OK); // the last one was hidden: nothing is left
	CHECK(e.done);
}
