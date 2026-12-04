#include <catch2/catch_test_macros.hpp>
#include "sn_proxy.hpp"

#include <stdexcept>

using namespace duckdb::servicenow;

TEST_CASE("proxy URLs", "[proxy]") {
	auto p = ParseProxy("http://proxy.corp:8080");
	CHECK(p.host == "proxy.corp");
	CHECK(p.port == 8080);
	CHECK(ParseProxy("http://proxy.corp").port == 80);
	CHECK(ParseProxy("https://proxy.corp/").port == 443);
	CHECK(ParseProxy("proxy.corp").port == 1080);
	CHECK(ParseProxy("proxy.corp:3128").port == 3128);
	auto auth = ParseProxy("http://user:p%40ss:w@proxy.corp:8080/");
	CHECK(auth.user == "user");
	CHECK(auth.password == "p@ss:w");
	CHECK(auth.host == "proxy.corp");
	CHECK(ParseProxy("http://user@proxy:1").user == "user");
	CHECK(ParseProxy("").host.empty());
}

TEST_CASE("an unusable proxy is an error that does not show the value", "[proxy][security]") {
	for (auto &v : {"http://user:hunter2@", "http://user:hunter2@host:99999", "http://user:hunter2@host:x", "socks5://user:hunter2@host"}) {
		try {
			ParseProxy(v);
			FAIL("accepted " << v);
		} catch (const std::invalid_argument &e) {
			CHECK(std::string(e.what()).find("hunter2") == std::string::npos);
			CHECK(std::string(e.what()).find("HTTPS_PROXY") != std::string::npos);
		}
	}
}

TEST_CASE("NO_PROXY", "[proxy]") {
	CHECK(NoProxyMatches("*", "acme.service-now.com", 443));
	CHECK(NoProxyMatches("localhost, .service-now.com", "acme.service-now.com", 443));
	CHECK(NoProxyMatches("service-now.com", "acme.service-now.com", 443));
	CHECK(NoProxyMatches("ACME.service-now.com", "acme.service-now.com", 443));
	CHECK_FALSE(NoProxyMatches("now.com", "acme.service-now.com", 443));
	CHECK(NoProxyMatches("acme.service-now.com:443", "acme.service-now.com", 443));
	CHECK_FALSE(NoProxyMatches("acme.service-now.com:8443", "acme.service-now.com", 443));
	CHECK_FALSE(NoProxyMatches("", "acme.service-now.com", 443));
	CHECK_FALSE(NoProxyMatches(" , ", "acme.service-now.com", 443));
}
