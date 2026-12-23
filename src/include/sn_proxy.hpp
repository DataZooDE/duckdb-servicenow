#pragma once
// Pure: HTTPS_PROXY as curl reads it. NO_PROXY is datazoo-http's TransportConfig::no_proxy.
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

} // namespace servicenow
} // namespace duckdb
