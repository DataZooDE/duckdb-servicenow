# Spikes S-1 … S-4

Source-verified on **DuckDB v2.0.1** (submodule `8d78114e`) and **v1.5.6** (tag clone).
Each spike becomes an executable SQL test when the code it needs exists. The phase is named below.
If one of those tests fails, this file and the HLD are amended in the same commit.

## S-1 — VARCHAR `sys_id` as the row identity for UPDATE/DELETE

**Finding: supported on both versions, no BIGINT map needed.**
`TableCatalogEntry::GetVirtualColumns()` and `GetRowIdColumns()` are virtual on both lines.
`Binder::BindRowIdColumns` (`src/planner/binder/statement/bind_update.cpp`) takes the row-id
column's **type from the virtual-column map entry**, not a hard-coded BIGINT. So `ServiceNowTableEntry`
returns one virtual column, `sys_id` (VARCHAR) under a custom `column_t` id, and lists it as the
row-id column. The UPDATE/DELETE operators then receive the `sys_id` strings directly.
2.0 binds by `ProjectionIndex(column_idx)`, 1.5.6 by a plain `column_idx`. The difference is
inside DuckDB, so our code needs no compat shim.
**Outcome (Phase 9):** confirmed on both lines, more simply than planned: the virtual column keeps DuckDB's id
`COLUMN_IDENTIFIER_ROW_ID` and its name `rowid`, only its type is VARCHAR. `SELECT rowid FROM sn.incident` shows the `sys_id`.
Table functions such as `servicenow_query` have no row id.
**Executable test:** Phase 9, `test/sql/mock/spike_s1_rowid.test`
(`UPDATE sn.incident SET state=2 WHERE number='INC0010001'` → the request log shows
`PATCH /api/now/table/incident/<sys_id>`).

## S-2 — one writer database per transaction

**Finding: enforced by DuckDB for any catalog, custom ones included.**
`ClientContext` (`src/main/client_context.cpp`) calls `MetaTransaction::ModifyDatabase` for every
database a statement modifies. Past the system and temp databases, that function throws
`TransactionException("Attempting to write to database %s in a transaction that has already modified
database %s …")`. That holds on both versions (1.5.6 quotes the names). Nothing is checked per
catalog type, so `ATTACH … (TYPE servicenow)` gets the same rule. Consequences, as in the HLD:
- `INSERT INTO sn.x SELECT … FROM local` works, because reading other databases is fine.
- Writing to `sn` and a local table in one transaction fails with DuckDB's own error (scenario 10).
- Two ServiceNow instances can't be written in one transaction. Plan scenario 9 ("second fails,
  error names the first as applied") is therefore unreachable inside one transaction. It is
  reformulated as two consecutive autocommit statements, and the error is DuckDB's.
**Executable test:** Phase 9, `test/sql/mock/spike_s2_single_writer.test`.

## S-3 — struct-child projection pushdown (`priority.value` only)

**Finding: available on both versions.**
`ColumnIndex` has child indexes and `IsPushdownExtract()`. `TableFunction::supports_pushdown_extract`
(`table_function_supports_pushdown_extract_t`) lets the scan accept a pushed-down `struct_extract`.
`RemoveUnusedColumns` tracks `PushdownExtractSupport`. The scan therefore learns, per STRUCT column,
whether only `.value`, only `.display`, or both are read, and picks
`sysparm_display_value=false|true|all` (HLD §7.1). If the planner doesn't push the extract for a
query shape, the scan requests `all`: still correct, just a larger payload.
**Outcome (Phase 4):** pushdown-extract is not needed. When a scan does not support it, DuckDB
(1.5.6 and 2.0.1) still passes the read members as `ColumnIndex` children (FULL_READ), so the
scan picks the display mode from `column_indexes` and keeps the STRUCT type. `.link` is built
locally from the value, so it counts as a value read. `true` is used only when every non-`sys_id`
column is a display-only struct (display values of plain columns are formatted for humans).
**Executable test:** Phase 4, `test/sql/mock/spike_s3_struct_pushdown.test` (the request log shows
`sysparm_display_value=false` for `SELECT priority.value …`).

## S-4 — OptimizerExtension rewrite for Aggregate API pushdown

**Finding: works on both versions with the same code.** `OptimizerExtension::optimize_function` runs after DuckDB's own optimizers and may
replace parts of the plan. The rule replaces `LOGICAL_AGGREGATE_AND_GROUP_BY` over a `servicenow_scan` by a `LogicalGet` of
`servicenow_aggregate` that reuses the group index and returns groups first, then the aggregates in their order; `ColumnBindingReplacer`
changes the bindings of the aggregates above it. `OptimizerExtension::Register` hides the registration difference, so no compat helper is needed.
A filter in between means that DuckDB re-checks something: no rewrite.
**Correction:** "filters only pushed into the get" was not enough. Expressions in a projection, extra arguments, FILTER, DISTINCT, `GROUPING()`
and repeated groups all look like this plan and must be refused one by one.
**Executable test:** `test/sql/mock/aggregate_pushdown.test`.
