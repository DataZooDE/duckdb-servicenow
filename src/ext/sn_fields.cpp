#include "sn_fields.hpp"
#include "sn_catalog.hpp"
#include "sn_encoded_query.hpp"
#include "sn_http.hpp"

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

//! The README's SQL notation (priority.display), where the API wants the field.
static bool IsMember(const string &name) {
	return name == "value" || name == "display" || name == "link";
}

[[noreturn]] static void ThrowMember(const string &function, const string &path, const ColumnSpec &field, const string &base, const string &argument,
                                     bool in_query) {
	if (!in_query) {
		throw BinderException(function + ": write " + argument + " := ['" + base + "'] and select " + path + " from the result");
	}
	throw BinderException(function + ": " + path + " in " + argument + " is SQL. An encoded query compares the stored value: " + base + "=..." +
	                      (field.kind == SnKind::REFERENCE ? " (or a field of the referenced record, such as " + base + ".name=...)" : ""));
}

ColumnSpec FieldResolver::Walk(const string &path, const string &argument, bool in_query) {
	auto parts = StringUtil::Split(path, '.');
	const TableSchema *table = &schema;
	ColumnSpec previous;
	string base; // the path up to it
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
		if (!found && i + 1 == parts.size() && i > 0 && IsMember(parts[i])) {
			ThrowMember(function, path, previous, base, argument, in_query);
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
		base += (base.empty() ? "" : ".") + found->name;
		if (found->kind == SnKind::CHOICE && i + 2 == parts.size() && IsMember(parts[i + 1])) {
			ThrowMember(function, path, *found, base, argument, in_query);
		}
		if (found->internal_type != "reference" || found->reference.empty()) {
			throw BinderException(function + ": " + found->name + " is not a reference, so " + path + " in " + argument + " cannot be read");
		}
		previous = *found;
		table = &Table(found->reference);
	}
	throw BinderException(function + ": an empty field name in " + argument);
}

ColumnSpec FieldResolver::Resolve(const string &path, const string &argument) {
	return Walk(StringUtil::Lower(path), argument, false);
}

void FieldResolver::CheckQuery(const string &encoded, const string &argument) {
	const string ignored = ". ServiceNow would ignore the condition and use all records";
	for (auto &f : QueryFields(encoded)) {
		// fields of a child table (cmdb_ci.ref_cmdb_ci_server.os), catalog variables and tags are in no dictionary of these tables
		const bool elsewhere = StringUtil::StartsWith(f.path, "ref_") || StringUtil::Contains(f.path, ".ref_") ||
		                       StringUtil::StartsWith(f.path, "variables.") || StringUtil::StartsWith(f.path, "sys_tags");
		if (!elsewhere && !f.path.empty()) {
			try {
				Walk(f.path, argument, true);
			} catch (const CatalogException &) { // a referenced table this user may not describe
			} catch (const PermissionException &) {
			} catch (const ForbiddenException &) {
			}
		}
		if (f.path.empty()) {
			throw BinderException(function + ": cannot read '" + f.term + "' in " + argument + ": a condition starts with the name of a field" + ignored);
		}
		if (!f.readable) {
			throw BinderException(function + ": cannot read '" + f.term + "' in " + argument + ": no operator that ServiceNow knows follows '" + f.path +
			                      "' (some are " + f.path + "=1, " + f.path + "IN1,2 and " + f.path + "ISEMPTY)" + ignored);
		}
	}
}

} // namespace servicenow
} // namespace duckdb
