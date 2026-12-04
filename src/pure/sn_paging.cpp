#include "sn_paging.hpp"

namespace duckdb {
namespace servicenow {

int64_t NextOffset(const std::string &link) {
	auto rel = link.find("rel=\"next\"");
	if (rel == std::string::npos) {
		return -1;
	}
	auto open = link.rfind('<', rel);
	auto close = link.rfind('>', rel);
	if (open == std::string::npos || close == std::string::npos || close < open) {
		return -1;
	}
	static const std::string kKey = "sysparm_offset=";
	auto key = link.find(kKey, open);
	if (key == std::string::npos || key > close) {
		return -1;
	}
	int64_t offset = 0;
	auto i = key + kKey.size(), start = i;
	for (; i < close && i - start < 16 && link[i] >= '0' && link[i] <= '9'; i++) {
		offset = offset * 10 + (link[i] - '0');
	}
	return i == start || i - start > 15 ? -1 : offset;
}

int64_t ParseCount(const std::string &h) {
	if (h.empty() || h.size() > 15 || h.find_first_not_of("0123456789") != std::string::npos) {
		return -1;
	}
	return std::stoll(h);
}

PageStep PageCursor::Advance(uint64_t rows, uint64_t page_size, const std::string &page_last, const std::string &link,
                             int64_t raw, bool counted) {
	const auto next = NextOffset(link);
	if (counted && link.empty() && raw >= 0) {
		if (rows >= static_cast<uint64_t>(raw)) {
			done = true; // every row of the query has arrived
			return PageStep::OK;
		}
		if (rows == 0) {
			return PageStep::OK; // all hidden, and the total says nothing about this page: ask again without a count
		}
	}
	if (rows == 0) {
		if (next > offset) {
			offset = next; // every row of this page is hidden from the user
		} else if (link.empty() && raw > 0) {
			offset += raw;
		} else {
			done = true;
		}
		return PageStep::OK;
	}
	done = rows < page_size && !link.empty() && next < 0;
	if (done) {
		return PageStep::OK;
	}
	if (page_last.empty()) {
		return PageStep::NO_SYS_ID;
	}
	if (page_last == last_sys_id) {
		return PageStep::NO_PROGRESS;
	}
	last_sys_id = page_last;
	offset = 0;
	return PageStep::OK;
}

} // namespace servicenow
} // namespace duckdb
