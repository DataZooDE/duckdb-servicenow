#pragma once
// Pure: cutting the sys_id key space into ranges for parallel streams (docs/design/phase-6-parallel-scans.md).
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace duckdb {
namespace servicenow {

//! 32 lower-case hex digits: the only ids whose key space can be computed with.
bool IsHexId(const std::string &id);

//! sys_id >= lo (> lo when exclusive) and sys_id < hi; an empty bound is open.
struct KeyRange {
	std::string lo;
	bool lo_exclusive = false;
	std::string hi;
};

//! False for an id that would change the meaning of the next query it is put into.
bool IsSafeKey(const std::string &id);

//! Encoded-query terms for the range, each ending in '^'. `last` is the last id already read ("" at the start).
std::string RangeQuery(const KeyRange &range, const std::string &last);

//! False for a hex id the instance should not have returned for this range: it ignored a bound.
bool InRange(const KeyRange &range, const std::string &id);

//! Rows expected in (last, hi) from the density of `rows` ids found in [first, last]. Never negative; only for
//! hex ids (0 otherwise).
double EstimateRest(uint64_t rows, const std::string &first, const std::string &last, const std::string &hi);

//! (last, open end) cut into at most `parts` equal slices: no gaps, no overlaps, strictly increasing hex bounds.
std::vector<KeyRange> SliceAfter(const std::string &last, uint64_t parts);

//! Boundaries after `last` and below `hi`, `pages` page widths apart, at most `parts` of them: where a stream in
//! a dense range cuts off work for others. Empty when the range is too narrow.
std::vector<std::string> SkewCuts(const std::string &first, const std::string &last, const std::string &hi,
                                  uint64_t pages, uint64_t parts);

//! The ranges nobody has started. Not synchronised: the caller holds its lock.
class RangeQueue {
public:
	void Push(std::vector<KeyRange> ranges);
	bool Take(KeyRange &out);
	size_t Size() const {
		return ranges.size();
	}
	//! After a page of `rows` ids in [first, last]: if a lot more is left in `current` than others find in the queue, cuts
	//! some of it off. Says whether it did.
	bool Share(KeyRange &current, uint64_t rows, const std::string &first, const std::string &last, uint64_t streams);
	//! Lowers `current.hi` to the first cut and queues the rest, as one step.
	void Split(KeyRange &current, const std::vector<std::string> &cuts);

private:
	std::deque<KeyRange> ranges;
};

} // namespace servicenow
} // namespace duckdb
