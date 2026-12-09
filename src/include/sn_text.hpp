#pragma once
#include "duckdb.hpp"

namespace duckdb {
class ExtensionLoader;
namespace servicenow {
//! servicenow_html_text(html): HTML fields as plain text.
void RegisterText(ExtensionLoader &loader);
} // namespace servicenow
} // namespace duckdb
