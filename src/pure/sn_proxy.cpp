#include "sn_proxy.hpp"

#include <cctype>
#include <stdexcept>

namespace duckdb {
namespace servicenow {

static std::string Lower(std::string s) {
	for (auto &c : s) {
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	}
	return s;
}

static int Hex(char c) {
	return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static std::string Decode(const std::string &s) {
	std::string out;
	for (size_t i = 0; i < s.size(); i++) {
		if (s[i] == '%' && i + 2 < s.size() && Hex(s[i + 1]) >= 0 && Hex(s[i + 2]) >= 0) {
			out += static_cast<char>(Hex(s[i + 1]) * 16 + Hex(s[i + 2]));
			i += 2;
		} else {
			out += s[i];
		}
	}
	return out;
}

[[noreturn]] static void Bad(const std::string &why) {
	throw std::invalid_argument("servicenow: cannot use the proxy in HTTPS_PROXY: " + why +
	                            ". Expected http://[user:password@]host[:port]");
}

ProxyConfig ParseProxy(const std::string &value) {
	ProxyConfig p;
	if (value.empty()) {
		return p;
	}
	auto rest = value;
	p.port = 1080; // curl's default without a scheme
	auto scheme_end = value.find("://");
	if (scheme_end != std::string::npos) {
		auto scheme = Lower(value.substr(0, scheme_end));
		if (scheme != "http" && scheme != "https") {
			Bad("only http and https proxies are supported");
		}
		p.port = scheme == "http" ? 80 : 443;
		rest = value.substr(scheme_end + 3);
	}
	auto at = rest.rfind('@');
	if (at != std::string::npos) {
		auto user = rest.substr(0, at);
		rest = rest.substr(at + 1);
		auto colon = user.find(':');
		p.user = Decode(user.substr(0, colon));
		p.password = colon == std::string::npos ? "" : Decode(user.substr(colon + 1));
	}
	rest = rest.substr(0, rest.find('/'));
	auto colon = rest.rfind(':');
	if (colon != std::string::npos) {
		auto port = rest.substr(colon + 1);
		rest = rest.substr(0, colon);
		if (port.empty() || port.size() > 5 || port.find_first_not_of("0123456789") != std::string::npos ||
		    std::stoi(port) < 1 || std::stoi(port) > 65535) {
			Bad("the port is not a number from 1 to 65535");
		}
		p.port = std::stoi(port);
	}
	if (rest.empty()) {
		Bad("it has no host");
	}
	p.host = rest;
	return p;
}

bool NoProxyMatches(const std::string &list, const std::string &host_p, int port) {
	auto host = Lower(host_p);
	size_t start = 0;
	while (start <= list.size()) {
		auto end = list.find(',', start);
		auto item = Lower(list.substr(start, end == std::string::npos ? std::string::npos : end - start));
		auto b = item.find_first_not_of(" \t"), e = item.find_last_not_of(" \t");
		item = b == std::string::npos ? "" : item.substr(b, e - b + 1);
		if (item == "*") {
			return true;
		}
		auto colon = item.rfind(':');
		if (colon != std::string::npos) {
			if (item.substr(colon + 1) == std::to_string(port)) {
				item.resize(colon);
			} else {
				item.clear();
			}
		}
		if (!item.empty() && item[0] == '.') {
			item.erase(0, 1);
		}
		if (!item.empty() &&
		    (host == item || (host.size() > item.size() && host.compare(host.size() - item.size(), item.size(), item) == 0 &&
		                      host[host.size() - item.size() - 1] == '.'))) {
			return true;
		}
		if (end == std::string::npos) {
			return false;
		}
		start = end + 1;
	}
	return false;
}

} // namespace servicenow
} // namespace duckdb
