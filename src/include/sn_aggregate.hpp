#pragma once
// The Aggregate API (/api/now/stats/<table>) as a table function and as a replacement for SQL aggregates
// (docs/design/phase-7-aggregates-topn.md).
#include "duckdb.hpp"
#include "sn_metadata.hpp"
#include "sn_secret.hpp"

namespace duckdb {
namespace servicenow {

enum class StatsKind { GROUP, COUNT, SUM, AVG, MIN, MAX };

struct StatsColumn {
	StatsKind kind;
	ColumnSpec field; // COUNT: none
	LogicalType type;
};

//! The type of an aggregate or group of this field, or false with the reason why not.
bool StatsType(StatsKind kind, const ColumnSpec &field, LogicalType &type, string &reason);

struct StatsBind : public TableFunctionData {
	Credentials creds;
	string base_url, catalog, table, query;
	vector<StatsColumn> columns; // in output order
	bool from_sql = false;       // stands for an aggregate in SQL
};

TableFunction StatsFunction();

} // namespace servicenow
} // namespace duckdb
