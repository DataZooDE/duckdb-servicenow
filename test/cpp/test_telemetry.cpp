#include <catch2/catch_test_macros.hpp>

#include "sn_telemetry.hpp"

#include <string>
#include <vector>

using namespace duckdb::servicenow;

namespace {
//! Records the calls the extension makes on the telemetry library, in order.
struct Recorder {
	std::vector<std::string> calls;
	std::string duckdb_version, product, product_version;
	void SetAPIKey(const std::string &) {
		calls.push_back("key");
	}
	void SetDuckDBVersion(const std::string &v) {
		calls.push_back("duckdb_version");
		duckdb_version = v;
	}
	void SetProduct(const std::string &name, const std::string &version, const std::string &) {
		calls.push_back("product");
		product = name;
		product_version = version;
	}
	void AssociateGroup(const std::string &, const std::string &) {
		calls.push_back("group");
	}
	void CaptureExtensionLoad(const std::string &, const std::string &) {
		calls.push_back("load");
	}
	static std::string GetDistinctId() {
		return "id";
	}
};
} // namespace

TEST_CASE("the load events carry the extension and the DuckDB version", "[telemetry]") {
	Recorder r;
	StartTelemetry(r, "2099.01.01", "v9.8.7");
	CHECK(r.duckdb_version == "v9.8.7");
	CHECK(r.product == "servicenow");
	CHECK(r.product_version == "2099.01.01");
	// the version is known before anything is captured
	CHECK(r.calls == std::vector<std::string> {"key", "duckdb_version", "product", "group", "load"});
}
