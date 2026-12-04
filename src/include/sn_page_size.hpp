#pragma once
// Pure: how many rows a request asks for. An instance takes time per cell, not per row or byte (docs/perf.md).
#include <cstdint>

namespace duckdb {
namespace servicenow {

//! `fields`: columns requested; `displayed`: how many of them also as display values. Calculated, not timed, so that the
//! same statement always sends the same requests.
uint64_t PageSizeFor(uint64_t fields, uint64_t displayed);

//! The next size to try after a page took too long; 0 when there is no point in a smaller one.
uint64_t SmallerPage(uint64_t size, uint64_t floor = 50);

} // namespace servicenow
} // namespace duckdb
