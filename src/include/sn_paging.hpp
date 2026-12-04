#pragma once
// Pure: when a keyset scan is finished, and what the next request asks for (HLD section 8).
#include <cstdint>
#include <string>

namespace duckdb {
namespace servicenow {

//! The sysparm_offset of the rel="next" entry of a Link header; -1 when there is no next page.
int64_t NextOffset(const std::string &link_header);

enum class PageStep {
	OK,
	NO_SYS_ID,  // more rows exist but the page gave no sys_id to continue from
	NO_PROGRESS // the instance returned the same page again: it ignores the keyset condition
};

//! A position in `... ^sys_id><last>^ORDERBYsys_id`. A short page is not the end: the instance may cap
//! sysparm_limit, and row-level ACLs hide records after the limit was applied (even a whole page).
struct PageCursor {
	std::string last_sys_id; // keyset position; empty before the first row
	int64_t offset = 0;      // only non-zero while stepping over pages whose rows are all hidden
	bool done = false;

	//! `raw`: X-Total-Count, -1 if absent. Without a count it is the rows of this page before ACLs hid some; with one
	//! (`counted`) the total of the query, which proves the end if all rows arrived; otherwise the caller must go on
	//! without a count. `link`: the Link header, sent only with a count and only if rows follow.
	PageStep Advance(uint64_t rows, uint64_t page_size, const std::string &page_last_sys_id, const std::string &link,
	                 int64_t raw = -1, bool counted = false);
};

//! X-Total-Count as a number; -1 when absent or not a number.
int64_t ParseCount(const std::string &header);

} // namespace servicenow
} // namespace duckdb
