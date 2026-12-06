#include "sn_version.hpp"

namespace duckdb {
namespace servicenow {

const char *ServiceNowVersionCString() {
	// CalVer YYYY.MM.DD, matching the release tag and the sibling DataZoo extensions.
	return "2026.12.06";
}

std::string ServiceNowVersion() {
	return ServiceNowVersionCString();
}

} // namespace servicenow
} // namespace duckdb
