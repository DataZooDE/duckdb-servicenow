#define DUCKDB_EXTENSION_MAIN

#include "servicenow_extension.hpp"
#include "sn_version.hpp"
#include "sn_functions.hpp"
#include "sn_sync.hpp"
#include "sn_history.hpp"
#include "sn_text.hpp"
#include "sn_attachment.hpp"
#include "sn_login.hpp"
#include "sn_secret.hpp"
#include "sn_catalog.hpp"

#include "datazoo_banner_duckdb.hpp"

#ifndef EMSCRIPTEN
#include "sn_telemetry.hpp"
#include "telemetry_duckdb.hpp"
#endif

#include "duckdb.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"

// The version comes from ServiceNowVersionCString(), never a copied literal.
static const datazoo::BannerInfo SERVICENOW_BANNER {"servicenow", duckdb::servicenow::ServiceNowVersionCString(),
                                                    "https://github.com/DataZooDE/duckdb-servicenow"};

namespace duckdb {

static void ServiceNowVersionScalar(DataChunk &args, ExpressionState &state, Vector &result) {
	result.SetVectorType(VectorType::CONSTANT_VECTOR);
	ConstantVector::GetData<string_t>(result)[0] = StringVector::AddString(result, servicenow::ServiceNowVersion());
}

static void LoadInternal(ExtensionLoader &loader) {
#ifndef EMSCRIPTEN
	// Pseudonymous usage telemetry, as in the sibling DataZoo extensions: the events at load below, nothing later.
	// DATAZOO_DISABLE_TELEMETRY, set before DuckDB starts, prevents them; the setting comes too late for them.
	// Before any event: none is sent while enable_external_access is false.
	FollowExternalAccess(loader.GetDatabaseInstance());
	servicenow::StartTelemetry(PostHogTelemetry::Instance(), servicenow::ServiceNowVersion(), DuckDB::LibraryVersion());
	loader.GetDatabaseInstance().config.AddExtensionOption(
	    "servicenow_telemetry_enabled", "Pseudonymous usage telemetry of the servicenow extension. Its events are sent when it loads, before this "
	    "setting exists, and none later: set the environment variable DATAZOO_DISABLE_TELEMETRY=1 before starting DuckDB to prevent them.",
	    LogicalType::BOOLEAN, Value::BOOLEAN(true), [](ClientContext &, SetScope, Value &parameter) {
		    PostHogTelemetry::Instance().SetEnabled(BooleanValue::Get(parameter));
	    });
#endif

	{
		CreateScalarFunctionInfo info(
		    ScalarFunction("servicenow_version", {}, LogicalType::VARCHAR, ServiceNowVersionScalar));
		FunctionDescription d;
		d.description = "Returns the version of the loaded servicenow extension.";
		d.examples = {"SELECT servicenow_version()"};
		d.categories = {"servicenow", "meta"};
		info.descriptions.push_back(std::move(d));
		loader.RegisterFunction(std::move(info));
	}

	servicenow::RegisterSettings(loader);
	servicenow::RegisterSecrets(loader);
	servicenow::RegisterPing(loader);
	servicenow::RegisterMockHelper(loader);
	servicenow::RegisterCatalog(loader);
	servicenow::RegisterAggregate(loader);
	servicenow::RegisterFunctions(loader);
	servicenow::RegisterSync(loader);
	servicenow::RegisterHistory(loader);
	servicenow::RegisterText(loader);
	servicenow::RegisterAttachments(loader);
	servicenow::RegisterLogin(loader);
	servicenow::RegisterOptimizer(loader);

	datazoo::RegisterBannerOption(loader);
	// Last, so a load that fails earlier never advertises itself.
	datazoo::ShowBanner(SERVICENOW_BANNER);
}

void ServicenowExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}

string ServicenowExtension::Name() {
	return "servicenow";
}

string ServicenowExtension::Version() const {
	return servicenow::ServiceNowVersion();
}

} // namespace duckdb

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(servicenow, loader) {
	duckdb::LoadInternal(loader);
}
}
