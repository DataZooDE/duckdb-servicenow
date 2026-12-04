#include "sn_url.hpp"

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

static bool IsLoopback(const std::string &host) {
	return host == "127.0.0.1" || host == "localhost" || host == "[::1]";
}

//! " (got ...)" for an error text; nothing when the input may hold credentials. `host:text` without a
//! numeric port can be user:password typed into the wrong place.
std::string ShownInput(const std::string &input) {
	auto authority = input.find("://");
	auto colon = input.rfind(':');
	bool odd_port = colon != std::string::npos && colon != authority &&
	                input.find_first_not_of("0123456789/", colon + 1) != std::string::npos;
	return odd_port || input.find_first_of("@?#") != std::string::npos ? std::string() : " (got " + input + ")";
}

InstanceUrl ParseInstance(const std::string &input, bool allow_insecure_loopback) {
	if (input.empty()) {
		throw std::invalid_argument("servicenow: INSTANCE is empty");
	}
	std::string s = input;
	while (!s.empty() && s.back() == '/') {
		s.pop_back();
	}
	auto scheme_end = s.find("://");
	if (scheme_end == std::string::npos) {
		// a host name (acme.service-now.com[:port]) or a bare instance name (dev12345)
		const bool host = s.find('.') != std::string::npos;
		for (char c : s) {
			if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && !(host && (c == '.' || c == ':'))) {
				throw std::invalid_argument("servicenow: INSTANCE must look like https://acme.service-now.com, or be the instance name alone (acme)" + ShownInput(input));
			}
		}
		s = "https://" + Lower(s) + (host ? "" : ".service-now.com");
		scheme_end = 5;
	}
	auto scheme = Lower(s.substr(0, scheme_end));
	auto rest = s.substr(scheme_end + 3);
	if (scheme != "https" && scheme != "http") {
		throw std::invalid_argument("servicenow: INSTANCE must use https://" + ShownInput(input));
	}
	if (rest.find_first_of("/?#@") != std::string::npos) {
		throw std::invalid_argument("servicenow: INSTANCE must look like https://acme.service-now.com, without path, "
		                            "query or credentials; put the login in USERNAME and PASSWORD" + ShownInput(input));
	}
	InstanceUrl u;
	u.secure = scheme == "https";
	u.port = u.secure ? 443 : 80;
	auto colon = rest.rfind(':');
	std::string host = rest;
	if (colon != std::string::npos && rest.find(']') == std::string::npos) {
		host = rest.substr(0, colon);
		auto port_str = rest.substr(colon + 1);
		if (port_str.empty() || port_str.size() > 5 ||
		    port_str.find_first_not_of("0123456789") != std::string::npos) {
			throw std::invalid_argument("servicenow: invalid port in INSTANCE" + ShownInput(input));
		}
		u.port = std::stoi(port_str);
		if (u.port < 1 || u.port > 65535) {
			throw std::invalid_argument("servicenow: invalid port in INSTANCE" + ShownInput(input));
		}
	}
	u.host = Lower(host);
	if (u.host.empty()) {
		throw std::invalid_argument("servicenow: INSTANCE has no host" + ShownInput(input));
	}
	if (!u.secure) {
		if (!IsLoopback(u.host)) {
			throw std::invalid_argument("servicenow: INSTANCE must use https://" + ShownInput(input));
		}
		if (!allow_insecure_loopback) {
			throw std::invalid_argument(
			    "servicenow: http:// on loopback needs SET servicenow_allow_insecure_loopback = true");
		}
	}
	u.base = scheme + "://" + u.host;
	if (u.port != (u.secure ? 443 : 80)) {
		u.base += ":" + std::to_string(u.port);
	}
	return u;
}

std::string UrlEncode(const std::string &s) {
	static const char *hex = "0123456789ABCDEF";
	std::string out;
	out.reserve(s.size() * 3);
	for (unsigned char c : s) {
		if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
			out.push_back(static_cast<char>(c));
		} else {
			out.push_back('%');
			out.push_back(hex[c >> 4]);
			out.push_back(hex[c & 0xF]);
		}
	}
	return out;
}

std::string QueryString(const std::vector<std::pair<std::string, std::string>> &params) {
	std::string out;
	for (auto &kv : params) {
		if (!out.empty()) {
			out.push_back('&');
		}
		out += UrlEncode(kv.first) + "=";
		if (kv.first != "sysparm_fields") {
			out += UrlEncode(kv.second);
			continue;
		}
		for (char c : kv.second) { // hundreds of names: a plain comma is legal here and a third as long
			out += c == ',' ? std::string(1, c) : UrlEncode(std::string(1, c));
		}
	}
	return out;
}

bool IsValidTableName(const std::string &table) {
	if (table.empty() || table.size() > 80) {
		return false;
	}
	for (char c : table) {
		if (!(std::islower(static_cast<unsigned char>(c)) || std::isdigit(static_cast<unsigned char>(c)) || c == '_')) {
			return false;
		}
	}
	return true;
}

bool IsValidSysId(const std::string &sys_id) {
	if (sys_id.size() != 32) {
		return false;
	}
	for (char c : sys_id) {
		if (!std::isxdigit(static_cast<unsigned char>(c))) {
			return false;
		}
	}
	return true;
}

std::string TablePath(const std::string &table, const std::string &sys_id) {
	if (!IsValidTableName(table)) {
		throw std::invalid_argument("servicenow: invalid table name '" + table + "'");
	}
	std::string path = "/api/now/table/" + table;
	if (!sys_id.empty()) {
		if (!IsValidSysId(sys_id)) {
			throw std::invalid_argument("servicenow: invalid sys_id '" + sys_id + "'");
		}
		path += "/" + sys_id;
	}
	return path;
}

} // namespace servicenow
} // namespace duckdb
