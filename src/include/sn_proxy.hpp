#pragma once
// Pure: HTTPS_PROXY / NO_PROXY, as curl reads them.
#include <string>

namespace duckdb {
namespace servicenow {

struct ProxyConfig {
	std::string host; // empty: no proxy
	int port = 0;
	std::string user, password;
};

//! http://[user[:password]@]host[:port][/] or host[:port]; port defaults to 80 for http, 443 for https,
//! 1080 without a scheme. Throws std::invalid_argument (never echoing the value) for anything else.
ProxyConfig ParseProxy(const std::string &value);

//! NO_PROXY: comma-separated hosts and domain suffixes, each with an optional :port, or '*'.
bool NoProxyMatches(const std::string &list, const std::string &host, int port);

} // namespace servicenow
} // namespace duckdb
