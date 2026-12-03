#define DUCKDB_EXTENSION_MAIN

#include "servicenow_extension.hpp"
#include "sn_version.hpp"

#include "duckdb.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

namespace duckdb {

static void LoadInternal(ExtensionLoader &loader) {
	// red stub: nothing registered yet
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
