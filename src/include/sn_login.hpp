#pragma once
#include "duckdb.hpp"

namespace duckdb {
class ExtensionLoader;
namespace servicenow {
//! servicenow_login(secret, open_browser := true, redirect_url := NULL): the authorization-code login
//! (docs/design/logins.md).
void RegisterLogin(ExtensionLoader &loader);
} // namespace servicenow
} // namespace duckdb
