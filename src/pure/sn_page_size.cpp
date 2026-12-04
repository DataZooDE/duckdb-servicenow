#include "sn_page_size.hpp"

#include <algorithm>

namespace duckdb {
namespace servicenow {

namespace {
constexpr uint64_t kCells = 20000; // one to three seconds on the instance measured
constexpr uint64_t kLargest = 10000;
constexpr uint64_t kSmallest = 200;
} // namespace

uint64_t PageSizeFor(uint64_t fields, uint64_t displayed) {
	return std::min(kLargest, std::max(kSmallest, kCells / std::max<uint64_t>(1, fields + displayed)));
}

uint64_t SmallerPage(uint64_t size, uint64_t floor) {
	return size <= floor ? 0 : std::max(floor, size / 2);
}

} // namespace servicenow
} // namespace duckdb
