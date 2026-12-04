#include "sn_partition.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>

namespace duckdb {
namespace servicenow {

namespace {

//! A sys_id as a 128-bit number; no __int128, MSVC has none.
struct Key {
	uint64_t hi = 0, lo = 0;

	bool operator<(const Key &o) const {
		return hi != o.hi ? hi < o.hi : lo < o.lo;
	}
	double ToDouble() const {
		return std::ldexp(static_cast<double>(hi), 64) + static_cast<double>(lo);
	}
};

Key Parse(const std::string &id) {
	Key k;
	for (size_t i = 0; i < 32; i++) {
		auto c = id[i];
		uint64_t digit = static_cast<uint64_t>(c <= '9' ? c - '0' : c - 'a' + 10);
		auto &half = i < 16 ? k.hi : k.lo;
		half = half << 4 | digit;
	}
	return k;
}

std::string Format(const Key &k) {
	static const char *hex = "0123456789abcdef";
	std::string s(32, '0');
	for (size_t i = 0; i < 16; i++) {
		s[15 - i] = hex[k.hi >> (4 * i) & 15];
		s[31 - i] = hex[k.lo >> (4 * i) & 15];
	}
	return s;
}

Key Sub(const Key &a, const Key &b) {
	return {a.hi - b.hi - (a.lo < b.lo ? 1 : 0), a.lo - b.lo};
}

//! False when the sum does not fit. By value: `out` may be one of the operands.
bool Add(Key a, Key b, Key &out) {
	out.lo = a.lo + b.lo;
	uint64_t carry = out.lo < a.lo ? 1 : 0;
	out.hi = a.hi + b.hi;
	bool over = out.hi < a.hi;
	out.hi += carry;
	return !over && !(carry && out.hi == 0);
}

bool Mul(const Key &a, uint32_t n, Key &out) {
	uint64_t carry = 0;
	uint32_t limbs[4] = {static_cast<uint32_t>(a.lo), static_cast<uint32_t>(a.lo >> 32), static_cast<uint32_t>(a.hi),
	                     static_cast<uint32_t>(a.hi >> 32)};
	for (auto &limb : limbs) {
		carry += static_cast<uint64_t>(limb) * n;
		limb = static_cast<uint32_t>(carry);
		carry >>= 32;
	}
	out.lo = static_cast<uint64_t>(limbs[1]) << 32 | limbs[0];
	out.hi = static_cast<uint64_t>(limbs[3]) << 32 | limbs[2];
	return carry == 0;
}

Key Div(const Key &a, uint32_t n, uint32_t &rest) {
	uint32_t limbs[4] = {static_cast<uint32_t>(a.hi >> 32), static_cast<uint32_t>(a.hi), static_cast<uint32_t>(a.lo >> 32),
	                     static_cast<uint32_t>(a.lo)};
	uint64_t r = 0;
	for (auto &limb : limbs) {
		r = r << 32 | limb;
		limb = static_cast<uint32_t>(r / n);
		r %= n;
	}
	rest = static_cast<uint32_t>(r);
	return {static_cast<uint64_t>(limbs[0]) << 32 | limbs[1], static_cast<uint64_t>(limbs[2]) << 32 | limbs[3]};
}

} // namespace

bool IsHexId(const std::string &id) {
	return id.size() == 32 && id.find_first_not_of("0123456789abcdef") == std::string::npos;
}

bool IsSafeKey(const std::string &id) {
	if (id.empty()) {
		return false;
	}
	std::string start;
	for (unsigned char c : id) {
		if (c == '^' || c < 0x20) {
			return false;
		}
		if (start.size() < 11) {
			start.push_back(static_cast<char>(std::tolower(c)));
		}
	}
	return start != "javascript:";
}

std::string RangeQuery(const KeyRange &r, const std::string &last) {
	std::string q;
	if (!last.empty()) {
		q = "sys_id>" + last + "^";
	} else if (!r.lo.empty()) {
		q = (r.lo_exclusive ? "sys_id>" : "sys_id>=") + r.lo + "^";
	}
	if (!r.hi.empty()) {
		q += "sys_id<" + r.hi + "^";
	}
	return q;
}

bool InRange(const KeyRange &r, const std::string &id) {
	if (!IsHexId(id)) {
		return true;
	}
	if (IsHexId(r.lo) && (id < r.lo || (r.lo_exclusive && id == r.lo))) {
		return false;
	}
	return !IsHexId(r.hi) || id < r.hi;
}

double EstimateRest(uint64_t rows, const std::string &first, const std::string &last, const std::string &hi) {
	if (rows < 2 || !IsHexId(first) || !IsHexId(last) || (!hi.empty() && !IsHexId(hi)) || !(first < last)) {
		return 0;
	}
	const double covered = Sub(Parse(last), Parse(first)).ToDouble();
	const double end = hi.empty() ? std::ldexp(1.0, 128) : Parse(hi).ToDouble();
	const double rest = hi.empty() || last < hi ? end - Parse(last).ToDouble() : 0;
	return rest <= 0 ? 0 : static_cast<double>(rows - 1) * rest / covered;
}

std::vector<KeyRange> SliceAfter(const std::string &last, uint64_t parts) {
	std::vector<KeyRange> out = {KeyRange {last, true, ""}};
	if (!IsHexId(last) || parts < 2) {
		return out;
	}
	const auto n = static_cast<uint32_t>(parts > 100000 ? 100000 : parts);
	const auto start = Parse(last);
	uint32_t rest;
	// (2^128 - last) / n without the 129th bit
	auto width = Div({~start.hi, ~start.lo}, n, rest);
	if (rest + 1 == n) {
		Add(width, {0, 1}, width);
	}
	auto previous = start;
	for (uint32_t i = 1; i < n; i++) {
		Key step, bound;
		if (!Mul(width, i, step) || !Add(start, step, bound) || !(previous < bound)) {
			break;
		}
		out.back().hi = Format(bound);
		out.push_back(KeyRange {Format(bound), false, ""});
		previous = bound;
	}
	return out;
}

std::vector<std::string> SkewCuts(const std::string &first, const std::string &last, const std::string &hi,
                                  uint64_t pages, uint64_t parts) {
	std::vector<std::string> cuts;
	if (!IsHexId(first) || !IsHexId(last) || (!hi.empty() && !IsHexId(hi)) || !(first < last)) {
		return cuts;
	}
	Key width;
	if (!Mul(Sub(Parse(last), Parse(first)), static_cast<uint32_t>(pages), width)) {
		return cuts;
	}
	auto at = Parse(last);
	while (cuts.size() < parts && Add(at, width, at)) {
		auto cut = Format(at);
		if (!hi.empty() && cut >= hi) {
			break;
		}
		cuts.push_back(cut);
	}
	return cuts;
}

void RangeQueue::Push(std::vector<KeyRange> more) {
	for (auto &r : more) {
		ranges.push_back(std::move(r));
	}
}

bool RangeQueue::Take(KeyRange &out) {
	if (ranges.empty()) {
		return false;
	}
	out = std::move(ranges.front());
	ranges.pop_front();
	return true;
}

bool RangeQueue::Share(KeyRange &current, uint64_t rows, const std::string &first, const std::string &last,
                       uint64_t streams) {
	constexpr uint64_t kPagesPerCut = 8;
	if (ranges.size() >= streams ||
	    EstimateRest(rows, first, last, current.hi) <= static_cast<double>(kPagesPerCut * rows)) {
		return false;
	}
	auto cuts = SkewCuts(first, last, current.hi, kPagesPerCut, streams);
	Split(current, cuts);
	return !cuts.empty();
}

void RangeQueue::Split(KeyRange &current, const std::vector<std::string> &cuts) {
	if (cuts.empty()) {
		return;
	}
	auto hi = current.hi;
	current.hi = cuts.front();
	for (size_t i = 0; i < cuts.size(); i++) {
		ranges.push_back(KeyRange {cuts[i], false, i + 1 < cuts.size() ? cuts[i + 1] : hi});
	}
}

} // namespace servicenow
} // namespace duckdb
