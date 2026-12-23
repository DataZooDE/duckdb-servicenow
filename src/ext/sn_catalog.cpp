// ATTACH '<instance>' AS sn (TYPE servicenow, SECRET sn, ...): an instance as a DuckDB catalog
// One schema, `main`; a table's entry is built from the dictionary on first
// lookup. Shape follows duckdb-sharepoint's catalog, which compiles against both DuckDB lines.
#include "sn_catalog.hpp"
#include "sn_decode.hpp"
#include "sn_functions.hpp"
#include "sn_meta.hpp"
#include "sn_paging.hpp"
#include "sn_result.hpp"
#include "sn_scan.hpp"
#include "sn_secret.hpp"
#include "sn_url.hpp"
#include "sn_write.hpp"

#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/entry_lookup_info.hpp"
#include "duckdb/catalog/similar_catalog_entry.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/constraints/unique_constraint.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/operator/logical_update.hpp"
#include "duckdb/storage/database_size.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/storage/table_storage_info.hpp"
#include "duckdb/transaction/transaction.hpp"
#include "duckdb/transaction/transaction_manager.hpp"

#include "duckdb_compat.hpp"
#include "yyjson.hpp"

#include <cctype>
#include <chrono>

namespace duckdb {
namespace servicenow {

namespace {

namespace detail {
template <class I>
auto SetSchemaName(I &info, const string &name, int) -> decltype(info.schema = name, void()) {
	info.schema = name;
}
template <class I>
auto SetSchemaName(I &info, const string &name, long)
    -> decltype(info.SetQualifiedName({{duckdb::Identifier(name)}, duckdb::Identifier()}), void()) {
	info.SetQualifiedName({{duckdb::Identifier(name)}, duckdb::Identifier()});
}
} // namespace detail

[[noreturn]] void NotSupported(const string &what) {
	throw NotImplementedException(what + " is not supported on an attached ServiceNow instance; change the "
	                                     "data model in ServiceNow");
}

[[noreturn]] void NotHere(const string &what) {
	throw NotImplementedException(what + " is not supported on an attached ServiceNow instance. To keep a result, create it in "
	                                     "a local database, for example: CREATE TABLE memory.main.my_copy AS SELECT ... "
	                                     "(with a database file, its name instead of memory)");
}

struct AttachConfig {
	string path;
	Credentials creds;
	bool writable = false;
	bool allow_delete = false;
	vector<string> include;
	Value write_routes;
};

class SnSchema;

//! WRITE_ROUTES {'<table or glob>': {'route': 'table' | 'import_set' | 'ire', ...}}: each pattern and its route.
vector<std::pair<string, string>> Routes(const Value &routes) {
	vector<std::pair<string, string>> out;
	if (routes.IsNull()) {
		return out;
	}
	auto route_of = [](const Value &v) -> string {
		if (v.type().id() == LogicalTypeId::STRUCT) {
			auto &names = StructType::GetChildTypes(v.type());
			for (idx_t i = 0; i < names.size(); i++) {
				if (StringUtil::Lower(duckdb_compat::Str(names[i].first)) == "route") {
					return StringUtil::Lower(StructValue::GetChildren(v)[i].ToString());
				}
			}
			return "";
		}
		return StringUtil::Lower(v.ToString());
	};
	if (routes.type().id() == LogicalTypeId::STRUCT) {
		auto &names = StructType::GetChildTypes(routes.type());
		for (idx_t i = 0; i < names.size(); i++) {
			out.emplace_back(StringUtil::Lower(duckdb_compat::Str(names[i].first)), route_of(StructValue::GetChildren(routes)[i]));
		}
	} else if (routes.type().id() == LogicalTypeId::MAP) {
		for (auto &entry : ListValue::GetChildren(routes)) {
			auto &kv = StructValue::GetChildren(entry);
			out.emplace_back(StringUtil::Lower(kv[0].ToString()), route_of(kv[1]));
		}
	} else {
		throw BinderException("WRITE_ROUTES is a struct of table patterns: WRITE_ROUTES {'cmdb_ci*': {'route': 'ire'}}");
	}
	for (auto &r : out) {
		if (r.second != "table" && r.second != "import_set" && r.second != "ire") {
			throw BinderException("WRITE_ROUTES: '" + r.first + "' has the route '" + r.second +
			                      "'; the routes are 'table', 'import_set' and 'ire'");
		}
	}
	return out;
}

//! A member of the first entry that matches the table (for example its data_source); "" if none.
string RouteMemberOf(const Value &routes, const string &table, const string &member) {
	if (routes.IsNull() || routes.type().id() != LogicalTypeId::STRUCT) {
		return "";
	}
	auto &names = StructType::GetChildTypes(routes.type());
	for (idx_t i = 0; i < names.size(); i++) {
		if (!MatchGlob(StringUtil::Lower(duckdb_compat::Str(names[i].first)), table)) {
			continue;
		}
		auto &entry = StructValue::GetChildren(routes)[i];
		if (entry.type().id() != LogicalTypeId::STRUCT) {
			return "";
		}
		auto &keys = StructType::GetChildTypes(entry.type());
		for (idx_t k = 0; k < keys.size(); k++) {
			if (StringUtil::Lower(duckdb_compat::Str(keys[k].first)) == member && !StructValue::GetChildren(entry)[k].IsNull()) {
				return StructValue::GetChildren(entry)[k].ToString();
			}
		}
		return "";
	}
	return "";
}

//! The route of the first pattern that matches the table; 'table' if none does.
string RouteOf(const Value &routes, const string &table) {
	for (auto &r : Routes(routes)) {
		if (MatchGlob(r.first, table)) {
			return r.second;
		}
	}
	return "table";
}


// --- Table: one ServiceNow table, typed from its dictionary ------------------------------------
class SnTable : public TableCatalogEntry {
public:
	SnTable(Catalog &catalog, SchemaCatalogEntry &schema, CreateTableInfo &info, TableSchema sn_p,
	        const Credentials &creds_p)
	    : SnTable(catalog, schema, info, info.columns.Copy(), std::move(sn_p)) {
		creds = creds_p;
	}

	// Pure in 2.0; a non-virtual member of the base before.
	const ColumnList &GetColumns() const {
		return own_columns;
	}
	unique_ptr<BaseStatistics> GetStatistics(ClientContext &, column_t) override {
		return nullptr;
	}
	TableFunction GetScanFunction(ClientContext &context, unique_ptr<FunctionData> &bind_data) override {
		bind_data = MakeScanBind(context, creds, sn, *this);
		auto fn = ScanFunction();
		Value streams;
		if (duckdb_compat::TryGetContextSetting(context, "servicenow_max_streams", streams) && !streams.IsNull() &&
		    streams.GetValue<int64_t>() > 1) {
			fn.order_preservation_type = OrderPreservationType::NO_ORDER; // otherwise loads would run on one thread
		}
		return fn;
	}
	TableStorageInfo GetStorageInfo(ClientContext &) override {
		return TableStorageInfo();
	}
	//! No indexes, no constraints: an UPDATE changes only its SET columns. DuckDB's default would turn an UPDATE of a list
	//! column into a delete and an insert of every column.
	void BindUpdateConstraints(Binder &, LogicalGet &, LogicalProjection &, LogicalUpdate &, ClientContext &) override {
	}
	//! The row id is the record's sys_id (spike S-1): UPDATE and DELETE receive it, and the scan reads it with the rows.
	virtual_column_map_t GetVirtualColumns() const override {
		virtual_column_map_t columns;
		columns.insert(make_pair(COLUMN_IDENTIFIER_ROW_ID, TableColumn("rowid", LogicalType::VARCHAR)));
		return columns;
	}
	vector<column_t> GetRowIdColumns() const override {
		return {COLUMN_IDENTIFIER_ROW_ID};
	}

	//! The definition of a placeholder (no ServiceNow columns known) must not create a table: COPY FROM DATABASE ...
	//! (SCHEMA) would copy the marker column. DuckDB checks the constraint when it creates the copy.
	unique_ptr<CreateInfo> GetInfo() const override {
		auto info = TableCatalogEntry::GetInfo();
		if (sn.columns.empty()) {
			using Column = std::decay_t<decltype(std::declval<UniqueConstraint>().GetColumnNames()[0])>;
			vector<Column> columns = {Column("columns not loaded: attach with INCLUDE")};
			info->Cast<CreateTableInfo>().constraints.push_back(make_uniq<UniqueConstraint>(std::move(columns), false));
		}
		return info;
	}

	TableSchema sn;
	Credentials creds;
	std::chrono::steady_clock::time_point loaded = std::chrono::steady_clock::now();
	uint64_t generation = 0; // of the shared metadata it was built from
	bool shown_known = false; // under the schema's lock
	uint64_t shown_epoch = 0; // rises when shown_known is reset: an answer asked for before is not kept
	string shown_field;

private:
	SnTable(Catalog &catalog, SchemaCatalogEntry &schema, CreateTableInfo &info, ColumnList columns, TableSchema sn_p)
	    : TableCatalogEntry(catalog, schema, info), sn(std::move(sn_p)), own_columns(std::move(columns)) {
	}
	ColumnList own_columns;
};

// --- Schema `main` ----------------------------------------------------------------------------
//! Table metadata of one instance as one principal sees it, shared by the catalogs of this process that attach it (a reading
//! and a writing ATTACH of one secret load each table once). The class is safe for concurrent use.
shared_ptr<MetadataCache> SharedMetadata(const Credentials &creds) {
	static mutex registry_lock;
	static std::map<string, weak_ptr<MetadataCache>> registry;
	auto key = creds.instance + '\x1f' + std::to_string(static_cast<int>(creds.kind)) + '\x1f' + Principal(creds);
	if (creds.kind == AuthKind::OAUTH_AUTHORIZATION_CODE) { // who logs in is not known at ATTACH: never shared across secrets
		key += '\x1f' + creds.secret_name;
	}
	lock_guard<mutex> guard(registry_lock);
	for (auto it = registry.begin(); it != registry.end();) { // drop caches no catalog uses any more
		it = it->second.expired() ? registry.erase(it) : std::next(it);
	}
	auto &slot = registry[key];
	auto cache = slot.lock();
	if (!cache) {
		cache = make_shared_ptr<MetadataCache>();
		slot = cache;
	}
	return cache;
}

class SnSchema : public SchemaCatalogEntry {
public:
	SnSchema(Catalog &catalog, CreateSchemaInfo &info, const AttachConfig &config_p)
	    : SchemaCatalogEntry(catalog, info), config(config_p), meta_owner(SharedMetadata(config_p.creds)), meta(*meta_owner) {
	}

	void Scan(ClientContext &context, CatalogType type, const std::function<void(CatalogEntry &)> &callback) override {
		if (type != CatalogType::TABLE_ENTRY) {
			return;
		}
		// SHOW TABLES, duckdb_tables() and duckdb_columns() all come here, so one answer must do for all: complete
		// tables with INCLUDE; otherwise names, and columns only where they are known.
		SnClient client(context, config.creds);
		if (client.LoginPending()) {
			return; // nothing to list yet; a query on one of its tables says how to log in
		}
		auto names = Names(context, client);
		if (!config.include.empty()) {
			Ensure(context, client, names);
		} else {
			vector<string> used; // these show their columns, so they are as fresh as a lookup would be
			{
				lock_guard<mutex> guard(lock);
				for (auto &kv : tables) {
					used.push_back(kv.first);
				}
			}
			Ensure(context, client, used);
		}
		lock_guard<mutex> guard(lock);
		for (auto &n : names) {
			auto it = tables.find(n);
			if (it != tables.end()) {
				callback(*it->second);
			} else if (config.include.empty()) {
				callback(Placeholder(n));
			}
		}
	}
	void Scan(CatalogType type, const std::function<void(CatalogEntry &)> &callback) override {
		if (type != CatalogType::TABLE_ENTRY) {
			return;
		}
		lock_guard<mutex> guard(lock);
		for (auto &kv : tables) {
			callback(*kv.second);
		}
	}

	optional_ptr<CatalogEntry> LookupEntry(CatalogTransaction transaction, const EntryLookupInfo &lookup) override {
		if (lookup.GetCatalogType() != CatalogType::TABLE_ENTRY || !transaction.context) {
			return nullptr;
		}
		auto table = Table(*transaction.context, StringUtil::Lower(string(lookup.GetEntryName())));
		return table ? optional_ptr<CatalogEntry>(table.get()) : nullptr;
	}

	//! "Did you mean ...?" after a typo. DuckDB asks every catalog, also about a local table: only names that are known
	//! already count then. After a lookup in this catalog failed, the names may be fetched once, quickly; an instance
	//! that does not answer must not replace DuckDB's own error.
	SimilarCatalogEntry GetSimilarEntry(CatalogTransaction transaction, const EntryLookupInfo &lookup) override {
		SimilarCatalogEntry result;
		if (lookup.GetCatalogType() != CatalogType::TABLE_ENTRY || !transaction.context) {
			return result;
		}
		const auto wanted = string(lookup.GetEntryName());
		const auto now = std::chrono::steady_clock::now();
		vector<string> names;
		bool fetch;
		{
			lock_guard<mutex> guard(lock);
			ForgetNamesIfRefreshed();
			names = known_names; // and what earlier hints and queries brought, without a request
			for (auto &kv : names_by_first) {
				names.insert(names.end(), kv.second.begin(), kv.second.end());
			}
			for (auto &kv : tables) {
				names.push_back(kv.first);
			}
			fetch = !names_valid && StringUtil::Lower(wanted) == last_miss && now >= no_names_before;
		}
		if (fetch) {
			try {
				// only names that start like the typo: one small request instead of every table name of the instance (about
				// 6,800 names, two seconds), for a hint
				const char first = wanted.empty() ? '\0' : static_cast<char>(std::tolower(static_cast<unsigned char>(wanted[0])));
				vector<string> starting;
				bool cached = false;
				{
					lock_guard<mutex> guard(lock);
					auto hit = names_by_first.find(first);
					if (hit != names_by_first.end()) { // DuckDB asks twice for one error
						starting = hit->second;
						cached = true;
					}
				}
				if (!cached && (std::isalnum(static_cast<unsigned char>(first)) || first == '_')) {
					SnClient client(*transaction.context, config.creds);
					client.BeQuick(5);
					for (auto &row : FetchAll(client, "sys_db_object", string("nameSTARTSWITH") + first, "name")) {
						auto it = row.find("name");
						if (it != row.end()) { // INCLUDE limits what is listed, not what can be queried: no filter here
							starting.push_back(it->second);
						}
					}
					lock_guard<mutex> guard(lock);
					if (meta.LastClear({}) == names_clear) { // read after the latest refresh of all tables: keep it
						names_by_first[first] = starting;
					}
				}
				names.insert(names.end(), starting.begin(), starting.end());
			} catch (const InterruptException &) {
				throw;
			} catch (std::exception &) {
				lock_guard<mutex> guard(lock);
				no_names_before = now + std::chrono::seconds(60);
				return result;
			}
		}
		for (auto &name : names) {
			auto score = StringUtil::SimilarityRating(name, wanted);
			if (score > result.score) {
				result.score = score;
				result.name = decltype(result.name)(name);
			}
		}
		return result;
	}

	optional_ptr<SnTable> Table(ClientContext &context, const string &name) {
		{
			lock_guard<mutex> guard(lock);
			auto it = tables.find(name);
			if (it != tables.end() && !Expired(context, *it->second)) {
				return it->second.get();
			}
			// DuckDB looks a missing table up more than once while it binds one statement
			if (name == last_miss && std::chrono::steady_clock::now() < missed_until) {
				return nullptr;
			}
		}
		if (!IsValidTableName(name)) {
			return nullptr;
		}
		SnClient client(context, config.creds);
		return Ensure(context, client, {name});
	}

	//! The text field that a reference to this table shows; "" if that is not certain.
	string ShownField(ClientContext &context, const string &name) {
		auto table = Table(context, name);
		if (!table) {
			return "";
		}
		uint64_t epoch;
		{
			lock_guard<mutex> guard(lock);
			if (table->shown_known) {
				return table->shown_field;
			}
			epoch = table->shown_epoch;
		}
		auto field = DisplayFilterField(table->sn);
		if (!field.empty() && table->sn.chain.size() > 1) { // a child table may show another of its inherited fields
			string chain;
			for (auto &t : table->sn.chain) {
				chain += (chain.empty() ? "" : ",") + t;
			}
			try {
				SnClient client(context, config.creds);
				ResultDoc rows;
				auto r = GetRows(client, TablePath("sys_dictionary_override"),
				                 {{"sysparm_query", "nameIN" + chain}, {"sysparm_fields", "display_override"}, {"sysparm_limit", "1000"}}, rows);
				bool none = ParseCount(r.Header("x-total-count")) == static_cast<int64_t>(rows.rows.size()); // none is hidden
				for (auto row : rows.rows) {
					none = none && Text(duckdb_yyjson::yyjson_obj_get(row, "display_override")) == "false";
				}
				field = none ? field : "";
			} catch (const InterruptException &) {
				throw;
			} catch (std::exception &) {
				field = "";
			}
		}
		lock_guard<mutex> guard(lock);
		if (table->shown_epoch != epoch) {
			return ""; // revalidated while we asked: this answer may be old, and no display filter is pushed is always exact
		}
		table->shown_known = true;
		table->shown_field = field;
		return field;
	}

	//! Drops the cached columns of one table (or all, empty name). Returns the tables dropped.
	vector<string> Refresh(const string &name) {
		std::vector<string> chain;
		if (!name.empty()) {
			lock_guard<mutex> guard(lock);
			auto it = tables.find(name);
			if (it != tables.end()) {
				chain = it->second->sn.chain;
			}
		}
		meta.Clear(name, chain);
		vector<string> dropped;
		lock_guard<mutex> guard(lock);
		version++;
		names_valid = false;
		known_names.clear();
		names_by_first.clear();
		last_miss.clear();
		for (auto it = tables.begin(); it != tables.end();) {
			auto next = std::next(it);
			if (name.empty() || it->first == name) {
				dropped.push_back(it->first);
				Retire(it);
			}
			it = next;
		}
		return dropped;
	}

	optional_ptr<CatalogEntry> CreateIndex(CatalogTransaction, CreateIndexInfo &, TableCatalogEntry &) override {
		NotSupported("CREATE INDEX");
	}
	optional_ptr<CatalogEntry> CreateFunction(CatalogTransaction, CreateFunctionInfo &) override {
		NotSupported("CREATE FUNCTION");
	}
	optional_ptr<CatalogEntry> CreateTable(CatalogTransaction, BoundCreateTableInfo &) override {
		NotHere("CREATE TABLE");
	}
	optional_ptr<CatalogEntry> CreateView(CatalogTransaction, CreateViewInfo &) override {
		NotHere("CREATE VIEW");
	}
	optional_ptr<CatalogEntry> CreateSequence(CatalogTransaction, CreateSequenceInfo &) override {
		NotSupported("CREATE SEQUENCE");
	}
	optional_ptr<CatalogEntry> CreateType(CatalogTransaction, CreateTypeInfo &) override {
		NotSupported("CREATE TYPE");
	}
	// Pure before 2.0 only: no `override`.
	optional_ptr<CatalogEntry> CreateTableFunction(CatalogTransaction, CreateTableFunctionInfo &) {
		NotSupported("CREATE FUNCTION");
	}
	optional_ptr<CatalogEntry> CreateCopyFunction(CatalogTransaction, CreateCopyFunctionInfo &) {
		NotSupported("CREATE FUNCTION");
	}
	optional_ptr<CatalogEntry> CreatePragmaFunction(CatalogTransaction, CreatePragmaFunctionInfo &) {
		NotSupported("CREATE FUNCTION");
	}
	optional_ptr<CatalogEntry> CreateCollation(CatalogTransaction, CreateCollationInfo &) {
		NotSupported("CREATE COLLATION");
	}
	void DropEntry(ClientContext &, DropInfo &) override {
		NotSupported("DROP");
	}
	void Alter(CatalogTransaction, AlterInfo &) override {
		NotSupported("ALTER");
	}

private:
	static int64_t Ttl(ClientContext &context) {
		Value v;
		const int64_t ttl = duckdb_compat::TryGetContextSetting(context, "servicenow_metadata_ttl", v) && !v.IsNull()
		                        ? v.GetValue<int64_t>()
		                        : 3600;
		return MinValue<int64_t>(ttl, 10LL * 365 * 86400);
	}
	bool Expired(ClientContext &context, const SnTable &table) {
		// a refresh through any catalog that shares this metadata makes it old here, too
		return meta.LastClear(table.sn.chain) > table.generation ||
		       std::chrono::steady_clock::now() - table.loaded >= std::chrono::seconds(Ttl(context));
	}

	//! A refresh of all tables through another catalog of this login also makes the names old here. Holds `lock`.
	void ForgetNamesIfRefreshed() {
		const auto last = meta.LastClear({});
		if (last != names_clear) {
			names_clear = last;
			names_valid = false;
			known_names.clear();
			names_by_first.clear();
		}
	}

	//! The names this catalog lists, read with one request and kept as long as other metadata.
	vector<string> Names(ClientContext &context, SnClient &client) {
		const auto now = std::chrono::steady_clock::now();
		uint64_t started;
		uint64_t clear;
		{
			lock_guard<mutex> guard(lock);
			ForgetNamesIfRefreshed();
			clear = names_clear;
			started = version;
			if (names_valid && now - names_loaded < std::chrono::seconds(Ttl(context))) {
				return known_names;
			}
		}
		Value streams; // one request at a time for a user who asked for one stream
		const bool parallel = !(duckdb_compat::TryGetContextSetting(context, "servicenow_max_streams", streams) &&
		                        !streams.IsNull() && streams.GetValue<int64_t>() <= 1);
		auto names = meta.List(client, config.include, parallel);
		lock_guard<mutex> guard(lock);
		// not after a refresh that came in between, through this catalog or another one of this login
		if (version == started && meta.LastClear({}) == clear) {
			known_names = names;
			names_loaded = now;
			names_valid = true;
		}
		return names;
	}

	//! A listed table whose columns are not known: one column "__" of type UNKNOWN (as DuckDB's Iceberg extension does).
	//! Only for listings: LookupEntry never returns it, and it is never turned into the real entry.
	SnTable &Placeholder(const string &name) {
		auto &entry = placeholders[name];
		if (!entry) {
			CreateTableInfo info(*this, duckdb_compat::FunctionName(name));
			info.columns.AddColumn(ColumnDefinition(duckdb_compat::FunctionName("__"), LogicalType::UNKNOWN));
			info.comment = Value("columns not loaded yet: use or DESCRIBE the table, or attach with INCLUDE");
			TableSchema schema;
			schema.name = name;
			entry = make_uniq<SnTable>(catalog, *this, info, schema, config.creds);
		}
		return *entry;
	}

	//! Queries may still hold an entry: it lives until DETACH.
	void Retire(std::map<string, unique_ptr<SnTable>>::iterator it) {
		retired.push_back(std::move(it->second));
		tables.erase(it);
	}

	//! Loads the names not loaded yet or expired; a failed request changes nothing. Returns the entry of the first
	//! name; null when the instance does not know it.
	optional_ptr<SnTable> Ensure(ClientContext &context, SnClient &client, const vector<string> &names) {
		for (int attempt = 0;; attempt++) {
			vector<string> todo;
			bool reload = false;
			uint64_t started;
			{
				lock_guard<mutex> guard(lock);
				started = version;
				for (auto &n : names) {
					auto it = tables.find(n);
					if (it == tables.end() || Expired(context, *it->second)) {
						reload = reload || it != tables.end();
						todo.push_back(n);
					}
				}
				if (todo.empty()) {
					auto it = names.empty() ? tables.end() : tables.find(names[0]);
					return it == tables.end() ? nullptr : it->second.get();
				}
			}
			const auto generation = meta.Generation(); // before the load: a refresh while it runs makes its result old
			auto loaded = meta.Load(client, todo, Ttl(context), reload);
			lock_guard<mutex> guard(lock);
			if (version != started && attempt < 5) {
				continue; // somebody asked for fresh metadata while this was on its way
			}
			for (auto &n : todo) { // a table that was dropped on the instance
				auto it = tables.find(n);
				if (it != tables.end() && !loaded.count(n)) {
					Retire(it);
				}
			}
			for (auto &kv : loaded) {
				auto it = tables.find(kv.first);
				if (it != tables.end()) {
					if (it->second->sn == kv.second.schema) {
						it->second->loaded = kv.second.since;
						it->second->generation = generation;
						it->second->shown_known = false; // the field it shows comes from overrides, not the columns: ask again
						it->second->shown_epoch++;
						continue;
					}
					Retire(it);
				}
				CreateTableInfo info(*this, duckdb_compat::FunctionName(kv.first));
				for (auto &c : kv.second.schema.columns) {
					info.columns.AddColumn(ColumnDefinition(duckdb_compat::FunctionName(c.name), LogicalTypeOf(c.kind)));
				}
				auto entry = make_uniq<SnTable>(catalog, *this, info, kv.second.schema, config.creds);
				entry->loaded = kv.second.since;
				entry->generation = generation;
				tables[kv.first] = std::move(entry);
			}
			auto it = names.empty() ? tables.end() : tables.find(names[0]);
			if (it == tables.end()) {
				last_miss = names.empty() ? "" : names[0];
				missed_until = std::chrono::steady_clock::now() + std::chrono::seconds(1);
				return nullptr;
			}
			return it->second.get();
		}
	}

	const AttachConfig &config;
	shared_ptr<MetadataCache> meta_owner;
	MetadataCache &meta;
	mutex lock;
	std::map<string, unique_ptr<SnTable>> tables;
	vector<unique_ptr<SnTable>> retired;
	std::map<string, unique_ptr<SnTable>> placeholders;
	uint64_t version = 0; // raised by Refresh: what was requested before is not published afterwards
	vector<string> known_names;
	bool names_valid = false;
	uint64_t names_clear = 0; // the shared metadata's LastClear({}) the names belong to
	std::chrono::steady_clock::time_point names_loaded;
	std::map<char, vector<string>> names_by_first; // names that start with a letter, for typo hints; cleared with the others
	std::chrono::steady_clock::time_point no_names_before; // after a failed attempt to fetch them for a suggestion
	string last_miss;
	std::chrono::steady_clock::time_point missed_until;
};

// --- Catalog ----------------------------------------------------------------------------------
class SnCatalog : public Catalog {
public:
	SnCatalog(AttachedDatabase &db, AttachConfig config_p) : Catalog(db), config(std::move(config_p)) {
	}

	void Initialize(bool) override {
		CreateSchemaInfo info;
		detail::SetSchemaName(info, "main", 0);
		main_schema = make_uniq<SnSchema>(*this, info, config);
	}
	string GetCatalogType() override {
		return "servicenow";
	}
	optional_ptr<CatalogEntry> CreateSchema(CatalogTransaction, CreateSchemaInfo &) override {
		NotSupported("CREATE SCHEMA");
	}
	optional_ptr<SchemaCatalogEntry> LookupSchema(CatalogTransaction, const EntryLookupInfo &lookup,
	                                              OnEntryNotFound if_not_found) override {
		if (StringUtil::CIEquals(string(lookup.GetEntryName()), "main")) {
			return main_schema.get();
		}
		if (if_not_found == OnEntryNotFound::RETURN_NULL) {
			return nullptr;
		}
		throw CatalogException("an attached ServiceNow instance has one schema, main, not '" +
		                       string(lookup.GetEntryName()) + "'");
	}
	void ScanSchemas(ClientContext &, std::function<void(SchemaCatalogEntry &)> callback) override {
		callback(*main_schema);
	}
	PhysicalOperator &PlanCreateTableAs(ClientContext &, PhysicalPlanGenerator &, LogicalCreateTable &,
	                                    PhysicalOperator &) override {
		NotHere("CREATE TABLE AS");
	}
	PhysicalOperator &PlanInsert(ClientContext &context, PhysicalPlanGenerator &planner, LogicalInsert &op,
	                             optional_ptr<PhysicalOperator> plan) override {
		return PlanSnInsert(context, planner, op, plan, op.table, Target(op.table));
	}
	PhysicalOperator &PlanDelete(ClientContext &context, PhysicalPlanGenerator &planner, LogicalDelete &op,
	                             PhysicalOperator &plan) override {
		return PlanSnDelete(context, planner, op, plan, op.table, Target(op.table));
	}
	PhysicalOperator &PlanUpdate(ClientContext &context, PhysicalPlanGenerator &planner, LogicalUpdate &op,
	                             PhysicalOperator &plan) override {
		return PlanSnUpdate(context, planner, op, plan, op.table, Target(op.table));
	}
	//! By default DuckDB would plan MERGE INTO (and, on 2.0, INSERT ... ON CONFLICT) with the three hooks above.
	PhysicalOperator &PlanMergeInto(ClientContext &, PhysicalPlanGenerator &, LogicalMergeInto &, PhysicalOperator &) override {
		throw NotImplementedException("MERGE INTO and INSERT ... ON CONFLICT are not supported on ServiceNow: use UPDATE for the "
		                              "records that exist and INSERT for the others"); // as sn_write.cpp kNoMerge
	}
	DatabaseSize GetDatabaseSize(ClientContext &) override {
		return DatabaseSize();
	}
	bool InMemory() override {
		return false;
	}
	string GetDBPath() override {
		return config.path;
	}
	void DropSchema(ClientContext &, DropInfo &) override {
		NotSupported("DROP SCHEMA");
	}
	//! Not left to CreateIndex: on the way there DuckDB writes into the bind data as if it were that of its own scan.
	unique_ptr<LogicalOperator> BindCreateIndex(Binder &, CreateStatement &, TableCatalogEntry &,
	                                            unique_ptr<LogicalOperator>) override {
		NotSupported("CREATE INDEX");
	}
	unique_ptr<LogicalOperator> BindAlterAddIndex(Binder &, TableCatalogEntry &, unique_ptr<LogicalOperator>,
	                                              unique_ptr<CreateIndexInfo>, unique_ptr<AlterTableInfo>) override {
		NotSupported("ALTER TABLE ... ADD PRIMARY KEY");
	}

	//! What a write to `table` needs: the login, the table's schema, and what the ATTACH allows.
	shared_ptr<WriteTarget> Target(TableCatalogEntry &table) {
		auto target = make_shared_ptr<WriteTarget>();
		target->catalog = duckdb_compat::Str(GetName());
		target->creds = config.creds;
		target->schema = static_cast<SnTable &>(table).sn;
		target->writable = config.writable;
		target->allow_delete = config.allow_delete;
		target->route = RouteOf(config.write_routes, target->schema.name);
		target->data_source = RouteMemberOf(config.write_routes, target->schema.name, "data_source");
		return target;
	}

	SnSchema &Main() {
		return *main_schema;
	}
	const AttachConfig &Config() const {
		return config;
	}

private:
	AttachConfig config;
	unique_ptr<SnSchema> main_schema;
};

// --- ATTACH ------------------------------------------------------------------------------------
const char *const kDuckOptions[] = {"type",        "read_only",     "readonly",      "read_write",
                                    "readwrite",   "access_mode",   "recovery_mode", "default_table",
                                    "hidden",      "block_size",    "row_group_size", "storage_version",
                                    "vacuum_rebuild_indexes"};

bool IsDuckOption(const string &key) {
	for (auto o : kDuckOptions) {
		if (key == o) {
			return true;
		}
	}
	return false;
}

unique_ptr<Catalog> SnAttach(optional_ptr<StorageExtensionInfo>, ClientContext &context, AttachedDatabase &db,
                             const string &name, AttachInfo &info, AttachOptions &) {
	AttachConfig config;
	config.path = info.path;
	string secret;
	bool explicit_access = false;
	for (auto &option : info.options) {
		auto key = StringUtil::Lower(option.first);
		if (key == "secret") {
			secret = option.second.ToString();
		} else if (key == "allow_delete") {
			config.allow_delete = BooleanValue::Get(option.second.DefaultCastAs(LogicalType::BOOLEAN));
		} else if (key == "include") {
			auto list = option.second.DefaultCastAs(LogicalType::LIST(LogicalType::VARCHAR));
			for (auto &v : ListValue::GetChildren(list)) {
				config.include.push_back(StringUtil::Lower(v.ToString()));
			}
		} else if (key == "write_routes") {
			config.write_routes = option.second;
			Routes(config.write_routes); // an unknown route is an error now, not at the first write
		} else if (key == "read_only" || key == "readonly" || key == "read_write" || key == "readwrite" ||
		           key == "access_mode") {
			explicit_access = true;
		} else if (!IsDuckOption(key)) {
			throw BinderException("unknown ATTACH option '" + key +
			                      "' for TYPE servicenow (known: SECRET, READ_ONLY, ALLOW_DELETE, INCLUDE, WRITE_ROUTES)");
		}
	}
	if (secret.empty()) {
		if (info.path.empty()) {
			throw BinderException("ATTACH needs the instance or a secret: ATTACH 'acme.service-now.com' AS " + name +
			                      " (TYPE servicenow), with a secret for it: CREATE SECRET (TYPE servicenow, INSTANCE "
			                      "'https://acme.service-now.com', USERNAME '...', PASSWORD '...')");
		}
		string base;
		try {
			base = ParseInstance(info.path, true).base; // a scheme-less loopback host may name an http mock; checked below
		} catch (std::invalid_argument &e) {
			throw BinderException(string("ATTACH path: ") + e.what());
		}
		secret = SecretForInstance(context, info.path, base, name);
	}
	config.creds = ResolveCredentials(context, secret);
	auto instance = ResolveInstance(context, config.creds);
	if (!info.path.empty()) {
		bool matches = false;
		try {
			matches = PathNamesInstance(info.path, ParseInstance(info.path, true).base, instance.base);
		} catch (std::invalid_argument &) {
		}
		if (!matches) {
			auto shown = ShownInput(info.path).empty() ? string() : " '" + info.path + "'";
			throw BinderException("ATTACH path" + shown + " is not the instance of secret " + secret + " (" + instance.base +
			                      "): ATTACH '" + AttachPath(instance.base) + "' AS " + name + " (TYPE servicenow, SECRET " + secret + ")");
		}
	}
	// read-only unless the ATTACH says otherwise
	config.writable = explicit_access && !db.IsReadOnly();
	if (config.allow_delete && !config.writable) {
		throw BinderException("ALLOW_DELETE true needs a writable ATTACH: ATTACH '" + AttachPath(instance.base) + "' AS " + name + " (TYPE servicenow, SECRET " + secret +
		                      ", READ_ONLY false, ALLOW_DELETE true)");
	}
	// One round trip: the instance answers and the credentials work. A secret that waits for servicenow_login attaches
	// without it: the login may come after ATTACH.
	if (config.creds.kind == AuthKind::OAUTH_AUTHORIZATION_CODE) {
		WatchRotations(context);
	}
	if (config.creds.kind == AuthKind::OAUTH_AUTHORIZATION_CODE && config.creds.login_id.empty()) {
		return make_uniq<SnCatalog>(db, std::move(config));
	}
	SnClient client(context, config.creds);
	client.Get(TablePath("sys_db_object"), {{"sysparm_limit", "1"},
	                                       {"sysparm_fields", "sys_id"},
	                                       {"sysparm_no_count", "true"},
	                                       {"sysparm_suppress_pagination_header", "true"}});
	return make_uniq<SnCatalog>(db, std::move(config));
}

unique_ptr<TransactionManager> SnCreateTransactionManager(optional_ptr<StorageExtensionInfo>, AttachedDatabase &db,
                                                         Catalog &) {
	return MakeSnTransactionManager(db);
}

class SnStorageExtension : public StorageExtension {
public:
	SnStorageExtension() {
		attach = SnAttach;
		create_transaction_manager = SnCreateTransactionManager;
	}
};

SnCatalog &GetSnCatalog(ClientContext &context, const string &name) {
	auto &catalog = Catalog::GetCatalog(context, duckdb_compat::Ident(name));
	if (catalog.GetCatalogType() != "servicenow") {
		throw InvalidInputException("'" + name + "' is not a ServiceNow catalog (ATTACH ... (TYPE servicenow))");
	}
	return static_cast<SnCatalog &>(catalog);
}

// --- servicenow_attach_writable(catalog) --------------------------------------------------------
void AttachWritable(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = state.GetContext();
	UnaryExecutor::Execute<string_t, bool>(args.data[0], result, args.size(), [&](string_t name) {
		return GetSnCatalog(context, name.GetString()).Config().writable;
	});
}

// --- servicenow_describe(catalog, table) --------------------------------------------------------
struct DescribeBind : public TableFunctionData {
	TableSchema schema;
};
struct DescribeState : public GlobalTableFunctionState {
	idx_t offset = 0;
};

unique_ptr<FunctionData> DescribeBindFn(ClientContext &context, TableFunctionBindInput &input,
                                        vector<LogicalType> &types, duckdb_compat::BindNames &names) {
	auto data = make_uniq<DescribeBind>();
	data->schema = DescribeTable(context, input.inputs[0].ToString(), input.inputs[1].ToString());
	types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	         LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::BOOLEAN,
	         LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BOOLEAN};
	duckdb_compat::AssignBindNames(names, {"column_name", "label", "internal_type", "reference", "defined_on",
	                                       "duckdb_type", "max_length", "read_only", "mandatory", "has_choices",
	                                       "display"});
	return std::move(data);
}

unique_ptr<GlobalTableFunctionState> DescribeInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<DescribeState>();
}

void DescribeScan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &bind = input.bind_data->Cast<DescribeBind>();
	auto &state = input.global_state->Cast<DescribeState>();
	idx_t n = 0;
	auto &cols = bind.schema.columns;
	while (state.offset < cols.size() && n < STANDARD_VECTOR_SIZE) {
		auto &c = cols[state.offset++];
		output.SetValue(0, n, Value(c.name));
		output.SetValue(1, n, Value(c.label));
		output.SetValue(2, n, Value(c.internal_type));
		output.SetValue(3, n, Value(c.reference));
		output.SetValue(4, n, Value(c.defined_on));
		output.SetValue(5, n, Value(LogicalTypeOf(c.kind).ToString()));
		output.SetValue(6, n, Value::INTEGER(c.max_length));
		output.SetValue(7, n, Value::BOOLEAN(c.read_only));
		output.SetValue(8, n, Value::BOOLEAN(c.mandatory));
		output.SetValue(9, n, Value::BOOLEAN(c.has_choices));
		output.SetValue(10, n, Value::BOOLEAN(c.name == bind.schema.display_column));
		n++;
	}
	duckdb_compat::SetChildCardinality(output, n);
}

// --- servicenow_refresh_metadata(catalog[, table]) ----------------------------------------------
struct RefreshBind : public TableFunctionData {
	string catalog, table;
};
struct RefreshState : public GlobalTableFunctionState {
	vector<std::pair<string, bool>> rows;
	idx_t offset = 0;
};

unique_ptr<FunctionData> RefreshBindFn(ClientContext &context, TableFunctionBindInput &input,
                                       vector<LogicalType> &types, duckdb_compat::BindNames &names) {
	auto data = make_uniq<RefreshBind>();
	data->catalog = input.inputs[0].ToString();
	if (input.inputs.size() > 1) {
		if (input.inputs[1].IsNull() || input.inputs[1].ToString().empty()) {
			throw InvalidInputException("servicenow_refresh_metadata: the table must be a non-empty name; leave it out to "
			                            "refresh all tables");
		}
		data->table = StringUtil::Lower(input.inputs[1].ToString());
	}
	GetSnCatalog(context, data->catalog);
	types = {LogicalType::VARCHAR, LogicalType::BOOLEAN};
	duckdb_compat::AssignBindNames(names, {"table_name", "was_cached"});
	return std::move(data);
}

unique_ptr<GlobalTableFunctionState> RefreshInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<RefreshBind>();
	auto state = make_uniq<RefreshState>();
	for (auto &t : GetSnCatalog(context, bind.catalog).Main().Refresh(bind.table)) {
		state->rows.emplace_back(t, true);
	}
	if (state->rows.empty() && !bind.table.empty()) {
		DescribeTable(context, bind.catalog, bind.table); // a typo is an error, not "was not cached"
		state->rows.emplace_back(bind.table, false);
	}
	return std::move(state);
}

void RefreshScan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<RefreshState>();
	idx_t n = 0;
	for (; state.offset < state.rows.size() && n < STANDARD_VECTOR_SIZE; state.offset++, n++) {
		output.SetValue(0, n, Value(state.rows[state.offset].first));
		output.SetValue(1, n, Value::BOOLEAN(state.rows[state.offset].second));
	}
	duckdb_compat::SetChildCardinality(output, n);
}

} // namespace

Credentials CredentialsOf(ClientContext &context, const string &catalog) {
	return GetSnCatalog(context, catalog).Config().creds;
}

AttachAccess AccessOf(ClientContext &context, const string &catalog) {
	auto &config = GetSnCatalog(context, catalog).Config();
	AttachAccess access;
	access.writable = config.writable;
	access.allow_delete = config.writable && config.allow_delete;
	return access;
}

TableCatalogEntry &CatalogTable(ClientContext &context, const string &catalog, const string &table) {
	auto &sn = GetSnCatalog(context, catalog);
	auto entry = sn.Main().Table(context, StringUtil::Lower(table));
	if (!entry) {
		throw CatalogException("ServiceNow table '" + table + "' does not exist on " + sn.Config().creds.instance +
		                       ", or this user may not see it");
	}
	return *entry;
}

TableSchema DescribeTable(ClientContext &context, const string &catalog, const string &table) {
	return CatalogTable(context, catalog, table).Cast<SnTable>().sn;
}

string ShownField(ClientContext &context, TableCatalogEntry &table, const string &name) {
	try {
		return table.ParentSchema().Cast<SnSchema>().ShownField(context, StringUtil::Lower(name));
	} catch (const InterruptException &) {
		throw;
	} catch (std::exception &) {
		return "";
	}
}

void RegisterCatalog(ExtensionLoader &loader) {
	auto &config = DBConfig::GetConfig(loader.GetDatabaseInstance());
	StorageExtension::Register(config, "servicenow", make_shared_ptr<SnStorageExtension>());
	RegisterScanFunctions(loader);

	ScalarFunction writable("servicenow_attach_writable", {LogicalType::VARCHAR}, LogicalType::BOOLEAN,
	                        AttachWritable);
	writable.SetFallible();
	CreateScalarFunctionInfo writable_info(Named(writable, {"catalog"}));
	FunctionDescription wd;
	wd.parameter_names = {"catalog"};
	wd.description = "servicenow_attach_writable(catalog): true if the instance was attached with READ_ONLY false.";
	wd.examples = {"SELECT servicenow_attach_writable('sn')"};
	wd.categories = {"servicenow"};
	writable_info.descriptions.push_back(std::move(wd));
	loader.RegisterFunction(std::move(writable_info));

	TableFunctionSet refresh(duckdb_compat::FunctionName("servicenow_refresh_metadata"));
	refresh.AddFunction(Named(TableFunction({LogicalType::VARCHAR}, RefreshScan, RefreshBindFn, RefreshInit), {"catalog"}));
	refresh.AddFunction(Named(TableFunction({LogicalType::VARCHAR, LogicalType::VARCHAR}, RefreshScan, RefreshBindFn, RefreshInit),
	                          {"catalog", "table"}));
	CreateTableFunctionInfo refresh_info(refresh);
	FunctionDescription rd;
	rd.parameter_names = {"catalog", "table"};
	rd.description = "servicenow_refresh_metadata(catalog[, table]): forget the cached columns of one attached table, or of all, so a field added in ServiceNow "
	                 "shows up in the next statement.";
	rd.examples = {"SELECT * FROM servicenow_refresh_metadata('sn', 'incident')",
	               "SELECT * FROM servicenow_refresh_metadata('sn')"};
	rd.categories = {"servicenow"};
	refresh_info.descriptions.push_back(std::move(rd));
	loader.RegisterFunction(std::move(refresh_info));

	TableFunction describe("servicenow_describe", {LogicalType::VARCHAR, LogicalType::VARCHAR}, DescribeScan,
	                       DescribeBindFn, DescribeInit);
	CreateTableFunctionInfo info(Named(describe, {"catalog", "table"}));
	FunctionDescription d;
	d.parameter_names = {"catalog", "table"};
	d.description = "servicenow_describe(catalog, table): the columns of an attached table as ServiceNow defines them "
	                "(internal type, reference target, DuckDB type, ...). Reference and choice fields are structs: compare "
	                "priority.value = '1' or priority.display = '1 - Critical', not priority = 1.";
	d.examples = {"SELECT * FROM servicenow_describe('sn', 'incident')"};
	d.categories = {"servicenow"};
	info.descriptions.push_back(std::move(d));
	loader.RegisterFunction(std::move(info));
}

} // namespace servicenow
} // namespace duckdb
