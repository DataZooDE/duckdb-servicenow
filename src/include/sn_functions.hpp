#pragma once
#include "duckdb.hpp"

namespace duckdb {
class ExtensionLoader;
namespace servicenow {
void RegisterPing(ExtensionLoader &loader);
void RegisterMockHelper(ExtensionLoader &loader);
} // namespace servicenow
} // namespace duckdb
