#pragma once
#include "duckdb.hpp"

namespace duckdb {
class ExtensionLoader;
namespace servicenow {

namespace naming_detail {
template <class F>
auto NameParameters(F &f, const vector<string> &names, int) -> decltype(f.GetSignature().GetParameter(0), void()) {
	for (idx_t i = 0; i < names.size() && i < f.GetSignature().GetParameterCount(); i++) {
		f.GetSignature().GetParameter(i).SetName(Identifier(names[i]));
	}
}
template <class F>
void NameParameters(F &, const vector<string> &, long) {
}
} // namespace naming_detail

//! Parameter names for duckdb_functions(): part of the signature on 2.0, of the FunctionDescription on 1.5
//! (set both).
template <class F>
F Named(F f, const vector<string> &names) {
	naming_detail::NameParameters(f, names, 0);
	return f;
}

void RegisterPing(ExtensionLoader &loader);
void RegisterAggregate(ExtensionLoader &loader);
void RegisterOptimizer(ExtensionLoader &loader);
void RegisterMockHelper(ExtensionLoader &loader);
//! servicenow_choices, servicenow_request, servicenow_last_commit
void RegisterFunctions(ExtensionLoader &loader);
} // namespace servicenow
} // namespace duckdb
