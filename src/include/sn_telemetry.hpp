#pragma once

#include <string>

namespace duckdb {
namespace servicenow {

//! The telemetry this extension sends when it loads (README, "Telemetry"): the product, its version and the DuckDB
//! version, then the load events. `T` is PostHogTelemetry in the extension and a recorder in the tests.
template <class T>
void StartTelemetry(T &telemetry, const std::string &version, const std::string &duckdb_version) {
	telemetry.SetAPIKey("phc_t3wwRLtpyEmLHYaZCSszG0MqVr74J6wnCrj9D41zk2t");
	telemetry.SetDuckDBVersion(duckdb_version); // before the events: they carry it
	telemetry.SetProduct("servicenow", version, "oss");
	telemetry.AssociateGroup("deployment", T::GetDistinctId());
	telemetry.CaptureExtensionLoad("servicenow", version);
}

} // namespace servicenow
} // namespace duckdb
