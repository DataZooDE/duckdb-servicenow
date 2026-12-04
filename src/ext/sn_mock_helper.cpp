// servicenow_mock_http(method, url[, body]): reach the test mock's /__mock endpoints from SQL.
// Loopback only, and only with servicenow_allow_insecure_loopback, so it is useless against real hosts.
#include "sn_functions.hpp"
#include "sn_http.hpp"

#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"

#include "duckdb_compat.hpp"

#include <stdexcept>

namespace duckdb {
namespace servicenow {

namespace {

string Call(ClientContext &context, const string &method, const string &url, const string &body) {
	auto scheme = url.find("://");
	auto path_start = scheme == string::npos ? string::npos : url.find('/', scheme + 3);
	auto origin = path_start == string::npos ? url : url.substr(0, path_start);
	auto target = path_start == string::npos ? string("/") : url.substr(path_start);
	InstanceUrl inst;
	try {
		inst = ParseInstance(origin, true);
	} catch (std::invalid_argument &) {
		throw InvalidInputException("servicenow_mock_http only reaches loopback http:// URLs (got " + url + ")");
	}
	if (inst.secure) {
		throw InvalidInputException("servicenow_mock_http only reaches loopback http:// URLs (got " + url + ")");
	}
	if (!AllowInsecureLoopback(context)) {
		throw InvalidInputException("servicenow_mock_http needs SET servicenow_allow_insecure_loopback = true");
	}
	auto r = PlainHttp(context, inst, method, target, body);
	if (r.status < 200 || r.status >= 300) {
		throw IOException("servicenow_mock_http " + method + " " + url + ": HTTP " + std::to_string(r.status) + " " + r.body);
	}
	return r.body;
}

void Fn(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = state.GetContext();
	auto count = args.size();
	for (idx_t i = 0; i < count; i++) {
		auto method = args.GetValue(0, i).ToString();
		auto url = args.GetValue(1, i).ToString();
		auto body = args.ColumnCount() > 2 ? args.GetValue(2, i).ToString() : string();
		result.SetValue(i, Value(Call(context, method, url, body)));
	}
}

} // namespace

void RegisterMockHelper(ExtensionLoader &loader) {
	ScalarFunctionSet set("servicenow_mock_http");
	ScalarFunction two({LogicalType::VARCHAR, LogicalType::VARCHAR}, LogicalType::VARCHAR, Fn);
	duckdb_compat::SetStability(two, FunctionStability::VOLATILE);
	two.SetFallible();
	set.AddFunction(Named(two, {"method", "url"}));
	ScalarFunction three({LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR}, LogicalType::VARCHAR, Fn);
	duckdb_compat::SetStability(three, FunctionStability::VOLATILE);
	three.SetFallible();
	set.AddFunction(Named(three, {"method", "url", "body"}));
	CreateScalarFunctionInfo info(set);
	FunctionDescription d;
	d.description = "Test helper: HTTP call to a loopback ServiceNow mock (e.g. /__mock/reset). Loopback only, "
	                "requires servicenow_allow_insecure_loopback.";
	d.parameter_names = {"method", "url", "body"};
	d.examples = {"SELECT servicenow_mock_http('POST', 'http://127.0.0.1:8099/__mock/reset')"};
	d.categories = {"servicenow", "test"};
	info.descriptions.push_back(std::move(d));
	loader.RegisterFunction(std::move(info));
}

} // namespace servicenow
} // namespace duckdb
