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

struct Credentials;
//! One entry of a choice list (sys_choice).
struct Choice {
	string value, label, dependent_value, language, defined_on;
	Value sequence;
	bool inactive = false;
};
//! The choice list of `field` as a form of `table` shows it: the list of the nearest table of `chain` (root first, the table
//! last) that has one, all languages, retired entries included, unsorted. Throws with advice if it cannot be read completely.
vector<Choice> NearestChoices(ClientContext &context, const Credentials &creds, const string &catalog, const string &table,
                              const std::vector<string> &chain, const string &field);

void RegisterPing(ExtensionLoader &loader);
void RegisterAggregate(ExtensionLoader &loader);
void RegisterOptimizer(ExtensionLoader &loader);
void RegisterMockHelper(ExtensionLoader &loader);
//! servicenow_choices, servicenow_request, servicenow_last_commit
void RegisterFunctions(ExtensionLoader &loader);
} // namespace servicenow
} // namespace duckdb
