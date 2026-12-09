// servicenow_html_text(html): the text of an HTML field (knowledge articles, descriptions) as a reader sees it.
#include "sn_text.hpp"

#include "sn_functions.hpp"
#include "sn_html.hpp"

#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"

namespace duckdb {
namespace servicenow {

namespace {

void HtmlText(DataChunk &args, ExpressionState &, Vector &result) {
	UnaryExecutor::Execute<string_t, string_t>(args.data[0], result, args.size(), [&](string_t html) {
		return StringVector::AddString(result, HtmlToText(html.GetString()));
	});
}

} // namespace

void RegisterText(ExtensionLoader &loader) {
	ScalarFunction html("servicenow_html_text", {LogicalType::VARCHAR}, LogicalType::VARCHAR, HtmlText);
	CreateScalarFunctionInfo info(Named(html, {"html"}));
	FunctionDescription d;
	d.parameter_names = {"html"};
	d.description = "servicenow_html_text(html): the text of an HTML field as a reader sees it: block elements as lines, list "
	                "items as '- ', entities decoded; scripts, styles, comments and hidden elements left out.";
	d.examples = {"SELECT number, servicenow_html_text(text) FROM sn.kb_knowledge"};
	d.categories = {"servicenow"};
	info.descriptions.push_back(std::move(d));
	loader.RegisterFunction(std::move(info));
}

} // namespace servicenow
} // namespace duckdb
