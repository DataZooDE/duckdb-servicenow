#include <catch2/catch_test_macros.hpp>
#include "sn_paging.hpp"
#include "sn_partition.hpp"

#include <algorithm>
#include <cstdio>
#include <map>
#include <random>
#include <set>

using namespace duckdb::servicenow;

static std::string Hex(uint64_t hi, uint64_t lo) {
	char buf[40];
	std::snprintf(buf, sizeof buf, "%016llx%016llx", static_cast<unsigned long long>(hi), static_cast<unsigned long long>(lo));
	return buf;
}
static const std::string kZero(32, '0');

TEST_CASE("only 32 lower-case hex digits are a key", "[partition]") {
	CHECK(IsHexId(Hex(1, 2)));
	for (auto &bad : {std::string("global"), std::string(""), std::string(31, 'a'), std::string(33, 'a'), std::string(32, 'A'), std::string(32, 'g')}) {
		CHECK_FALSE(IsHexId(bad));
	}
}

TEST_CASE("range conditions", "[partition]") {
	CHECK(RangeQuery({"", false, ""}, "") == "");
	CHECK(RangeQuery({"aa", false, "bb"}, "") == "sys_id>=aa^sys_id<bb^");
	CHECK(RangeQuery({"aa", true, ""}, "") == "sys_id>aa^");
	CHECK(RangeQuery({"aa", false, "bb"}, "ab") == "sys_id>ab^sys_id<bb^");
	CHECK(RangeQuery({"", false, ""}, "ab") == "sys_id>ab^");
}

TEST_CASE("ids outside a range are noticed", "[partition]") {
	KeyRange r {Hex(1, 0), false, Hex(2, 0)};
	CHECK(InRange(r, Hex(1, 0)));
	CHECK(InRange(r, Hex(1, 5)));
	CHECK_FALSE(InRange(r, Hex(2, 0)));
	CHECK_FALSE(InRange(r, Hex(0, 5)));
	CHECK_FALSE(InRange({Hex(1, 0), true, ""}, Hex(1, 0)));
	CHECK(InRange(r, "global")); // the instance's own order decides where such an id belongs
}

TEST_CASE("slices cover everything after the last id, without overlap", "[partition]") {
	for (uint64_t parts : {1, 2, 3, 16, 1000}) {
		auto slices = SliceAfter(Hex(0x10, 0), parts);
		INFO(parts);
		REQUIRE(slices.size() == parts);
		CHECK(slices.front().lo == Hex(0x10, 0));
		CHECK(slices.front().lo_exclusive);
		CHECK(slices.back().hi.empty());
		for (size_t i = 1; i < slices.size(); i++) {
			CHECK(slices[i].lo == slices[i - 1].hi);
			CHECK_FALSE(slices[i].lo_exclusive);
			CHECK(IsHexId(slices[i].lo));
			CHECK(slices[i].lo > slices[i - 1].lo);
		}
	}
	auto half = SliceAfter(kZero, 2);
	CHECK(half[0].hi == Hex(0x8000000000000000ull, 0));
	CHECK(SliceAfter(Hex(~0ull, ~0ull - 1), 16).size() <= 2); // hardly any space left
	CHECK(SliceAfter(Hex(~0ull, ~0ull), 16).size() == 1);
	CHECK(SliceAfter("global", 16).size() == 1);
}

TEST_CASE("the estimate follows the density just seen", "[partition]") {
	// 1000 ids in the first 1/1000 of the key space: about 999000 to come
	auto rest = EstimateRest(1000, kZero, Hex(~0ull / 1000, 0), "");
	CHECK(rest > 990000);
	CHECK(rest < 1010000);
	CHECK(EstimateRest(1000, kZero, Hex(100, 0), Hex(200, 0)) > 900);
	CHECK(EstimateRest(1000, kZero, Hex(100, 0), Hex(200, 0)) < 1100);
	CHECK(EstimateRest(1, Hex(1, 0), Hex(1, 0), "") == 0); // one row says nothing
	CHECK(EstimateRest(1000, "global", Hex(1, 0), "") == 0);
	CHECK(EstimateRest(1000, kZero, Hex(5, 0), Hex(5, 0)) == 0);
}

TEST_CASE("skew cuts are page widths apart and inside the range", "[partition]") {
	auto cuts = SkewCuts(Hex(0, 1000), Hex(0, 2000), Hex(1, 0), 8, 3);
	REQUIRE(cuts.size() == 3);
	CHECK(cuts[0] == Hex(0, 10000));
	CHECK(cuts[1] == Hex(0, 18000));
	CHECK(cuts[2] == Hex(0, 26000));
	CHECK(SkewCuts(Hex(0, 1000), Hex(0, 2000), Hex(0, 15000), 8, 3) == std::vector<std::string> {Hex(0, 10000)});
	CHECK(SkewCuts(Hex(0, 1000), Hex(0, 2000), Hex(0, 9000), 8, 3).empty());
	CHECK(SkewCuts(Hex(0, 5), Hex(0, 5), "", 8, 3).empty());
	CHECK(SkewCuts("global", Hex(0, 5), "", 8, 3).empty());
	CHECK(SkewCuts(Hex(1, 0), Hex(~0ull, 0), "", 8, 3).empty()); // the next width would overflow the key space
}

// --- the whole scheme against a simulated instance ----------------------------------------------------
namespace {
struct Instance {
	std::map<std::string, bool> rows; // id -> readable; ordered as the instance orders them
	uint64_t cap = 1000000;
	bool links = false; // real instances send Link only with a count

	//! One page: the readable ids, and whether rel="next" is set.
	std::vector<std::string> Get(const KeyRange &r, const PageCursor &c, uint64_t limit, std::string &link, int64_t &raw) const {
		limit = std::min(limit, cap);
		auto it = !c.last_sys_id.empty() ? rows.upper_bound(c.last_sys_id)
		          : r.lo_exclusive       ? rows.upper_bound(r.lo)
		                                 : rows.lower_bound(r.lo);
		auto end = r.hi.empty() ? rows.end() : rows.lower_bound(r.hi);
		for (int64_t skip = c.offset; skip > 0 && it != end; skip--) {
			++it;
		}
		std::vector<std::string> page;
		uint64_t n = 0;
		for (; it != end && n < limit; ++it, n++) {
			if (it->second) {
				page.push_back(it->first);
			}
		}
		raw = static_cast<int64_t>(n);
		if (!links) {
			link.clear();
			return page;
		}
		link = it != end ? "<x?sysparm_offset=" + std::to_string(c.offset + static_cast<int64_t>(limit)) + ">;rel=\"next\""
		                 : "<x?sysparm_offset=0>;rel=\"first\"";
		return page;
	}
};

struct Stream {
	bool busy = false;
	KeyRange range;
	PageCursor cursor;
};
} // namespace

TEST_CASE("simulation: every readable row is read exactly once, whatever the keys and the schedule", "[partition][property]") {
	std::mt19937_64 rng(20261204);
	auto below = [&](uint64_t n) { return rng() % n; };
	size_t splits = 0, parallel = 0;
	for (int round = 0; round < 400; round++) {
		Instance inst;
		const int shape = round % 5;
		const uint64_t n = below(3000);
		for (uint64_t i = 0; i < n; i++) {
			std::string id = shape == 0 ? Hex(rng(), rng())                                          // random
			                 : shape == 1 ? (below(10) ? Hex(rng() >> 16, rng()) : Hex(rng(), rng())) // 90 % share a prefix
			                 : shape == 2 ? Hex(0xabcull << 52, i * 3)                                // a counter
			                 : shape == 3 ? (below(50) ? Hex(rng(), rng()) : "global_" + std::to_string(i)) // hand-made ids
			                              : Hex(below(4) << 62, rng() >> 40);                         // four clusters
			inst.rows[id] = round % 3 != 2 || below(4) != 0;
		}
		uint64_t page = 1 + below(40), streams = 1 + below(6);
		if (below(3) == 0) {
			inst.cap = 1 + below(20);
		}
		std::multiset<std::string> seen;
		RangeQueue queue;
		std::string link;
		int64_t raw = -1;
		inst.links = round % 2 == 0;
		// page 1
		KeyRange all;
		PageCursor first;
		auto rows = inst.Get(all, first, page, link, raw);
		for (auto &id : rows) {
			seen.insert(id);
		}
		REQUIRE(first.Advance(rows.size(), page, rows.empty() ? "" : rows.back(), link, raw) == PageStep::OK);
		std::vector<Stream> pool(streams);
		if (!first.done) {
			if (rows.size() > 1 && IsHexId(rows.back()) && first.offset == 0 && streams > 1) {
				queue.Push(SliceAfter(rows.back(), streams * 4));
				parallel++;
			} else { // as today: one stream continues where page 1 ended
				pool[0] = Stream {true, all, first};
			}
		}
		size_t requests = 0;
		while (true) {
			// any stream may be the next to run; a stream that found the queue empty is gone for good
			std::vector<size_t> able;
			for (size_t i = 0; i < pool.size(); i++) {
				if (!pool[i].busy) {
					pool[i].busy = queue.Take(pool[i].range);
					if (pool[i].busy) {
						pool[i].cursor = PageCursor();
					}
				}
				if (pool[i].busy) {
					able.push_back(i);
				}
			}
			if (able.empty()) {
				break;
			}
			auto &s = pool[able[below(able.size())]];
			REQUIRE(++requests < 200000);
			auto got = inst.Get(s.range, s.cursor, page, link, raw);
			for (auto &id : got) {
				REQUIRE(InRange(s.range, id));
				seen.insert(id);
			}
			REQUIRE(s.cursor.Advance(got.size(), page, got.empty() ? "" : got.back(), link, raw) == PageStep::OK);
			if (s.cursor.done) {
				s.busy = false;
			} else if (!got.empty()) {
				splits += queue.Share(s.range, got.size(), got.front(), got.back(), streams);
			}
			if (page > 1 && below(40) == 0) { // the instance did not manage a page: all later ones are smaller
				page = std::max<decltype(page)>(1, page / 2);
			}
		}
		INFO("round " << round << " shape " << shape << " rows " << n << " page " << page << " cap " << inst.cap << " streams " << streams);
		size_t readable = 0;
		for (auto &kv : inst.rows) {
			readable += kv.second;
			REQUIRE(seen.count(kv.first) == (kv.second ? 1u : 0u));
		}
		REQUIRE(seen.size() == readable);
	}
	CHECK(parallel > 100);
	CHECK(splits > 100);
}

TEST_CASE("a record id that would change the next query is recognised", "[partition]") {
	CHECK(IsSafeKey("0123456789abcdef0123456789abcdef"));
	CHECK(IsSafeKey("global"));
	CHECK(IsSafeKey("com.glide.x_y-1 z"));
	CHECK_FALSE(IsSafeKey("5^ORsys_id>0"));
	CHECK_FALSE(IsSafeKey("JavaScript:gs.sleep(1)"));
	CHECK_FALSE(IsSafeKey(""));
	CHECK_FALSE(IsSafeKey("a\nb"));
}
