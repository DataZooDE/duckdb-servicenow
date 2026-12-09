#pragma once
#include "duckdb.hpp"

namespace duckdb {
class ExtensionLoader;
namespace servicenow {
//! servicenow_attachment_content(catalog, sys_id | sys_ids): attachments' bytes through the Attachment API.
void RegisterAttachments(ExtensionLoader &loader);
} // namespace servicenow
} // namespace duckdb
