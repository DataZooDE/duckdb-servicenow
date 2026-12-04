// servicenow_ping(secret): one authenticated round trip to the instance.
#include "sn_functions.hpp"
#include "sn_http.hpp"

#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb_compat.hpp"

#include <chrono>

namespace duckdb {
namespace servicenow {

namespace {

struct PingBind : public TableFunctionData {
	Credentials creds;
};

struct PingState : public GlobalTableFunctionState {
	bool done = false;
};

unique_ptr<FunctionData> Bind(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
                              duckdb_compat::BindNames &names) {
	auto data = make_uniq<PingBind>();
	data->creds = ResolveCredentials(context, input.inputs[0].ToString());
	types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::BOOLEAN, LogicalType::DOUBLE};
	duckdb_compat::AssignBindNames(names, {"instance", "http_status", "ok", "latency_ms"});
	return std::move(data);
}

unique_ptr<GlobalTableFunctionState> Init(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<PingState>();
}

void Scan(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<PingState>();
	if (state.done) {
		duckdb_compat::SetChildCardinality(output, 0);
		return;
	}
	state.done = true;
	auto &bind = input.bind_data->Cast<PingBind>();
	SnClient client(context, bind.creds);
	auto t0 = std::chrono::steady_clock::now();
	auto r = client.Get("/api/now/table/sys_db_object", {{"sysparm_limit", "1"},
	                                                {"sysparm_fields", "sys_id"},
	                                                {"sysparm_no_count", "true"},
	                                                {"sysparm_suppress_pagination_header", "true"}});
	auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
	output.SetValue(0, 0, Value(client.Instance().base));
	output.SetValue(1, 0, Value::INTEGER(r.status));
	output.SetValue(2, 0, Value::BOOLEAN(true));
	output.SetValue(3, 0, Value::DOUBLE(ms));
	duckdb_compat::SetChildCardinality(output, 1);
}

} // namespace

void RegisterPing(ExtensionLoader &loader) {
	TableFunction fn("servicenow_ping", {LogicalType::VARCHAR}, Scan, Bind, Init);
	CreateTableFunctionInfo info(Named(fn, {"secret"}));
	FunctionDescription d;
	d.parameter_names = {"secret"};
	d.description = "servicenow_ping(secret): one request with the credentials of a TYPE servicenow secret, the same one "
	                "ATTACH makes. If it succeeds, ATTACH does too; if not, the error is the instance's own text.";
	d.examples = {"SELECT * FROM servicenow_ping('sn')"};
	d.categories = {"servicenow"};
	info.descriptions.push_back(std::move(d));
	loader.RegisterFunction(std::move(info));
}

} // namespace servicenow
} // namespace duckdb
