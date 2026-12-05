#pragma once
// INSERT, UPDATE and DELETE on an attached instance: staged per transaction, sent at COMMIT (docs/design/phase-9-writes.md).
#include "duckdb.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "sn_flush.hpp"
#include "sn_metadata.hpp"
#include "sn_secret.hpp"

namespace duckdb {
class PhysicalPlanGenerator;
class PhysicalOperator;
class LogicalInsert;
class LogicalUpdate;
class LogicalDelete;
class TransactionManager;
class AttachedDatabase;
namespace servicenow {

//! What a write to one table of an attached instance needs.
struct WriteTarget {
	string catalog;
	Credentials creds;
	TableSchema schema;
	bool writable = false;
	bool allow_delete = false;
	string route = "table";
	string data_source; // route 'ire'
};

PhysicalOperator &PlanSnInsert(ClientContext &context, PhysicalPlanGenerator &planner, LogicalInsert &op,
                               optional_ptr<PhysicalOperator> plan, TableCatalogEntry &table, shared_ptr<WriteTarget> target);
PhysicalOperator &PlanSnUpdate(ClientContext &context, PhysicalPlanGenerator &planner, LogicalUpdate &op, PhysicalOperator &plan,
                               TableCatalogEntry &table, shared_ptr<WriteTarget> target);
PhysicalOperator &PlanSnDelete(ClientContext &context, PhysicalPlanGenerator &planner, LogicalDelete &op, PhysicalOperator &plan,
                               TableCatalogEntry &table, shared_ptr<WriteTarget> target);

//! "'sn' is attached read-only. To change records, ..." with the complete ATTACH that allows it.
string ReadOnlyText(const string &catalog, const string &secret);
string NoDeleteText(const string &catalog, const string &secret);

unique_ptr<TransactionManager> MakeSnTransactionManager(AttachedDatabase &db);

//! The outcome of the last COMMIT that wrote to a ServiceNow catalog on this connection: servicenow_last_commit().
struct CommitLog : public ClientContextState {
	mutex lock;
	string instance;
	std::vector<Change> changes;
	static shared_ptr<CommitLog> Get(ClientContext &context);
};

void RegisterWriteSettings(DBConfig &config);

//! Before DuckDB's optimizer folds `WHERE true` away: a DELETE on a ServiceNow table without WHERE is refused.
void CheckWritePlan(LogicalOperator &plan);

} // namespace servicenow
} // namespace duckdb
