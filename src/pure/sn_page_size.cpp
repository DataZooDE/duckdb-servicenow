#include "sn_page_size.hpp"

#include <algorithm>

namespace duckdb {
namespace servicenow {

namespace {
constexpr uint64_t kCells = 20000; // one to three seconds on the instance measured
constexpr uint64_t kLargest = 10000;
constexpr uint64_t kSmallest = 200;
constexpr uint64_t kFloor = 50; // after failures
} // namespace

uint64_t PageSizeFor(uint64_t fields, uint64_t displayed) {
	return std::min(kLargest, std::max(kSmallest, kCells / std::max<uint64_t>(1, fields + displayed)));
}

uint64_t SmallerPage(uint64_t size) {
	return size <= kFloor ? 0 : std::max(kFloor, size / 2);
}

} // namespace servicenow
} // namespace duckdb
