#include "sn_fields.hpp"
#include "sn_catalog.hpp"
#include "sn_encoded_query.hpp"

#include "duckdb/common/string_util.hpp"

#include <map>

namespace duckdb {
namespace servicenow {

FieldResolver::FieldResolver(ClientContext &context_p, string function_p, string catalog_p, TableSchema schema_p)
    : context(context_p), function(std::move(function_p)), catalog(std::move(catalog_p)), schema(std::move(schema_p)) {
}

const TableSchema &FieldResolver::Table(const string &name) {
	if (name == schema.name) {
		return schema;
	}
	auto it = others.find(name);
	if (it == others.end()) {
		it = others.emplace(name, DescribeTable(context, catalog, name)).first;
	}
	return it->second;
}

ColumnSpec FieldResolver::Walk(const string &path, const string &argument, bool in_query) {
	auto parts = StringUtil::Split(path, '.');
	const TableSchema *table = &schema;
	for (idx_t i = 0; i < parts.size(); i++) {
		const ColumnSpec *found = nullptr;
		string similar;
		double best = 0.5;
		for (auto &c : table->columns) {
			if (c.name == parts[i]) {
				found = &c;
				break;
			}
			auto score = StringUtil::SimilarityRating(c.name, parts[i]);
			if (score > best) {
				best = score;
				similar = c.name;
			}
		}
		if (!found) {
			throw BinderException(function + ": table " + table->name + " has no field '" + parts[i] + "' (" +
			                      (parts.size() > 1 ? path + " " : "") + "in " + argument + ")" +
			                      (similar.empty() ? "" : ". Did you mean '" + similar + "'?") +
			                      (in_query ? (similar.empty() ? "." : "") + string(" ServiceNow would ignore the condition and use all records") : ""));
		}
		if (i + 1 == parts.size()) {
			auto result = *found;
			result.name = path;
			return result;
		}
		if (found->internal_type != "reference" || found->reference.empty()) {
			throw BinderException(function + ": " + found->name + " is not a reference, so " + path + " in " + argument + " cannot be read");
		}
		table = &Table(found->reference);
	}
	throw BinderException(function + ": an empty field name in " + argument);
}

ColumnSpec FieldResolver::Resolve(const string &path, const string &argument) {
	return Walk(StringUtil::Lower(path), argument, false);
}

void FieldResolver::CheckQuery(const string &encoded, const string &argument) {
	for (auto &f : QueryFields(encoded)) {
		// fields of a child table, catalog variables and tags are not in the table's dictionary
		if (StringUtil::StartsWith(f.path, "ref_") || StringUtil::StartsWith(f.path, "variables.") || f.path == "sys_tags" ||
		    StringUtil::StartsWith(f.path, "sys_tags.")) {
			continue;
		}
		try {
			Walk(f.path, argument, true);
		} catch (const CatalogException &) { // a referenced table this user may not describe
		}
		if (!f.is_condition) {
			throw BinderException(function + ": '" + f.path + "' in " + argument + " has no operator (for example " + f.path +
			                      "=true). ServiceNow would ignore it and use all records");
		}
	}
}

} // namespace servicenow
} // namespace duckdb
