// servicenow_attachment_content(catalog, sys_id | [sys_id, ...]): attachments' bytes, read with the catalog's login through
// the Attachment API, which applies the rights of the record an attachment belongs to.
#include "sn_attachment.hpp"

#include "sn_catalog.hpp"
#include "sn_encode.hpp"
#include "sn_functions.hpp"
#include "sn_error.hpp"
#include "sn_http.hpp"

#include "duckdb/common/error_data.hpp"

#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb_compat.hpp"
#include "yyjson.hpp"

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace servicenow {

namespace {

const char *const kContent = "servicenow_attachment_content";

[[noreturn]] void ContentError(const string &text) {
	throw InvalidInputException("%s: %s", kContent, text);
}

struct ContentBind : public TableFunctionData {
	Credentials creds;
	vector<string> ids;
};

struct ContentState : public GlobalTableFunctionState {
	idx_t next = 0;
};

unique_ptr<FunctionData> ContentBindFn(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
                                       duckdb_compat::BindNames &names) {
	if (input.inputs[0].IsNull()) {
		ContentError("the catalog is NULL");
	}
	if (input.inputs[1].IsNull()) {
		ContentError("the sys_id is NULL: did the lookup of the attachment find nothing?");
	}
	auto bind = make_uniq<ContentBind>();
	bind->creds = CredentialsOf(context, input.inputs[0].ToString());
	vector<Value> given;
	if (input.inputs[1].type().id() == LogicalTypeId::LIST) {
		given = ListValue::GetChildren(input.inputs[1]);
	} else {
		given.push_back(input.inputs[1]);
	}
	for (auto &v : given) {
		if (v.IsNull()) {
			ContentError("the list of sys_ids holds a NULL");
		}
		auto id = v.ToString();
		if (!IsSysId(id)) {
			ContentError("'" + id + "' is not the sys_id of an attachment (32 lowercase hex digits, from sys_attachment)");
		}
		bind->ids.push_back(id);
	}
	types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BIGINT, LogicalType::VARCHAR,
	         LogicalType::VARCHAR, LogicalType::BLOB};
	duckdb_compat::AssignBindNames(names,
	                               {"sys_id", "file_name", "content_type", "size_bytes", "table_name", "table_sys_id", "content"});
	return std::move(bind);
}

unique_ptr<GlobalTableFunctionState> ContentInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<ContentState>();
}

string Text(yyjson_val *v) {
	return v && yyjson_is_str(v) ? string(yyjson_get_str(v)) : string();
}

//! The limit, at least 1 byte and less than a BLOB's 4 GiB.
int64_t MaxBytes(ClientContext &context) {
	Value v;
	if (duckdb_compat::TryGetContextSetting(context, "servicenow_max_attachment_bytes", v) && !v.IsNull()) {
		auto n = v.GetValue<int64_t>();
		if (n < 1 || n >= (int64_t(1) << 32)) {
			ContentError("servicenow_max_attachment_bytes must be between 1 and 4294967295, not " + std::to_string(n));
		}
		return n;
	}
	return 64LL << 20;
}

//! A file name for an error text: chosen by whoever uploaded the file, so without control characters and cut short.
string Shown(const string &name) {
	string out;
	for (unsigned char c : name) {
		if (c >= 0x20 && c != 0x7f) {
			out += static_cast<char>(c);
		}
		if (out.size() >= 100) {
			out += "...";
			break;
		}
	}
	return "'" + out + "'";
}

void ContentScan(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &bind = input.bind_data->Cast<ContentBind>();
	auto &state = input.global_state->Cast<ContentState>();
	if (state.next >= bind.ids.size()) {
		duckdb_compat::SetChildCardinality(output, 0);
		return;
	}
	const auto &id = bind.ids[state.next++];
	SnClient client(context, bind.creds);
	// the record of the attachment: its name, type and size, and whether the user may read it
	auto meta = client.SendRaw("GET", "/api/now/attachment/" + id, {}, "", "application/json");
	if (meta.status == 404 || meta.status == 403) {
		ContentError("no attachment " + id + " that you may read: it does not exist, or you may not read the record it "
		             "belongs to (the Attachment API applies that record's rights)");
	}
	if (meta.status < 200 || meta.status >= 300) {
		ContentError(FormatError(ParseError(meta.status, client.Redact(meta.body)), "GET", "/api/now/attachment/" + id));
	}
	auto doc = yyjson_read(meta.body.data(), meta.body.size(), 0);
	auto result = doc ? yyjson_obj_get(yyjson_doc_get_root(doc), "result") : nullptr;
	if (!result || !yyjson_is_obj(result)) {
		if (doc) {
			yyjson_doc_free(doc);
		}
		ContentError("the answer for attachment " + id + " holds no record");
	}
	auto file_name = Text(yyjson_obj_get(result, "file_name"));
	auto content_type = Text(yyjson_obj_get(result, "content_type"));
	auto size_text = Text(yyjson_obj_get(result, "size_bytes"));
	auto table_name = Text(yyjson_obj_get(result, "table_name"));
	auto table_sys_id = Text(yyjson_obj_get(result, "table_sys_id"));
	yyjson_doc_free(doc);
	const auto max = MaxBytes(context);
	const int64_t size = size_text.empty() ? -1 : std::atoll(size_text.c_str());
	if (size > max) {
		ContentError("attachment " + id + " (" + Shown(file_name) + ") has " + std::to_string(size) + " bytes, more than " +
		             "servicenow_max_attachment_bytes (" + std::to_string(max) + "): SET servicenow_max_attachment_bytes = " +
		             std::to_string(size) + " to read it");
	}
	HttpResponse file;
	try {
		file = client.Download("/api/now/attachment/" + id + "/file", static_cast<size_t>(max));
	} catch (ResponseTooLong &) {
		ContentError("attachment " + id + " (" + Shown(file_name) + ") is longer than servicenow_max_attachment_bytes (" +
		             std::to_string(max) + "); raise it to read it");
	} catch (ForbiddenException &) {
		throw;
	} catch (IOException &e) {
		ContentError(ErrorData(e).RawMessage());
	}
	output.SetValue(0, 0, Value(id));
	output.SetValue(1, 0, file_name.empty() ? Value(LogicalType::VARCHAR) : Value(file_name));
	output.SetValue(2, 0, content_type.empty() ? Value(LogicalType::VARCHAR) : Value(content_type));
	output.SetValue(3, 0, Value::BIGINT(static_cast<int64_t>(file.body.size())));
	output.SetValue(4, 0, table_name.empty() ? Value(LogicalType::VARCHAR) : Value(table_name));
	output.SetValue(5, 0, table_sys_id.empty() ? Value(LogicalType::VARCHAR) : Value(table_sys_id));
	output.SetValue(6, 0, Value::BLOB(const_data_ptr_cast(file.body.data()), file.body.size()));
	duckdb_compat::SetChildCardinality(output, 1);
}

} // namespace

void RegisterAttachments(ExtensionLoader &loader) {
	TableFunctionSet set(duckdb_compat::FunctionName(kContent));
	set.AddFunction(
	    Named(TableFunction({LogicalType::VARCHAR, LogicalType::VARCHAR}, ContentScan, ContentBindFn, ContentInit), {"catalog", "sys_id"}));
	set.AddFunction(Named(TableFunction({LogicalType::VARCHAR, LogicalType::LIST(LogicalType::VARCHAR)}, ContentScan,
	                                    ContentBindFn, ContentInit),
	                      {"catalog", "sys_ids"}));
	CreateTableFunctionInfo info(set);
	FunctionDescription d;
	d.parameter_names = {"catalog", "sys_id"};
	d.description = "servicenow_attachment_content(catalog, sys_id or list of sys_ids): attachments with their bytes as a BLOB, "
	                "read with the catalog's login; only attachments of records you may read.";
	d.examples = {"COPY (SELECT content FROM servicenow_attachment_content('sn', '<sys_id>')) TO 'file.csv' (FORMAT blob)"};
	d.categories = {"servicenow"};
	info.descriptions.push_back(std::move(d));
	loader.RegisterFunction(std::move(info));
}

} // namespace servicenow
} // namespace duckdb
