# Phase 10: the mirror (`servicenow_sync`) and governed writes (`import_set`, `ire`)

Status: implemented; revised after the design review (crew review 14), the phase-end review (crew review 15, which lists what was
built differently) and the user's decisions of 2026-12-05. HLD §10.3 and §11,
BRD BR-30…34, UC-2, UC-3, acceptance 5.

**Decided by the user:** both parts in one phase; objects on the developer instance may be created (§5); deletes through the audit
with a fallback; records the user can no longer see are removed from the mirror, behind a guard; import-set writes go to the staging
table, opt-in through `WRITE_ROUTES`; default overlap 1 hour; `CALL servicenow_sync(...)`, refused inside a transaction.

## What the instance showed *(read-only probes, 2026-12-05)*

- `sys_audit_delete`: `X-Total-Count` 707 for `tablename=incident`, **0 rows visible** to the test user. The count is taken before row
  ACLs, so "count > 0, nothing visible" proves the rows are hidden.
- Staging tables exist (they extend `sys_import_set_row`); transform maps are not readable without import roles.
- IRE data sources are the choices of `cmdb_ci.discovery_source`.

## 1. Mirror: `servicenow_sync`

```sql
CALL servicenow_sync('sn', 'incident', target := 'lake.main.incident', query := 'active=true',
                     fields := ['number', 'state', 'assigned_to'], deletes := 'auto', overlap := INTERVAL 1 HOUR);
```

One result row per run: `run_id`, `target`, `mode` (`full | incremental`), `rows_read`, `inserted`, `updated`, `left_query`,
`deleted`, `restored`, `deletes_by` (`audit | reconcile | none`), `watermark`, `duration` (INTERVAL), `conversion_failures`, `note`.

### 1.1 Execution

- **Refused inside an explicit transaction** ("servicenow_sync commits on its own; run it outside BEGIN ... COMMIT") and for a target in
  a ServiceNow catalog. All work happens at execution (never at bind, so EXPLAIN and PREPARE do nothing), exactly once.
- It runs SQL on an **internal connection** of the same database: `servicenow_*` settings and `TimeZone` are copied from the caller,
  the caller's interrupt is forwarded (the internal query runs through a pending query that checks it), conversion failures are counted
  into the result row.
- **One transaction on the target** (DuckLake: one snapshot, after the claim's own; measured in Phase 11). Reading the ServiceNow catalog in it is allowed (S-2); the delta lives in a
  temporary table. Any error rolls the whole run back. The result row says whether the run committed.
- **Concurrent runs:** the state row is claimed first in a short transaction of its own (`run_id`, compare-and-set on a lock column with
  a stale timeout); a second run on the same target fails with "another servicenow_sync of <target> is running since ...".
- State tables live in the target database, schema `_servicenow` (`sync_state`, `sync_runs`), created on first use. Identifiers are
  quoted, values bound.

### 1.2 One run

1. **State** for the target: instance, user, table, query, fields, generation, extraction cursor, audit cursor, last reconcile, the
   column list. A state for another instance, table, query or field list is an error showing both sides; `full := true` drops the
   target and the state and loads anew (generation + 1). A target that is missing or empty while the state has a cursor → full load.
2. **Schema** by name: the target has `sys_id`, `sys_updated_on` and the requested columns, with the live table's types (STRUCTs as
   `sn.<table>`). A field added in ServiceNow and requested (no `fields`: all) → `ALTER TABLE ADD COLUMN` and a **backfill** of that column
   in the same run. A field dropped in ServiceNow keeps its column (NULL from now on, said in `note`). A changed type fails, target and
   state unchanged, with "re-create it with full := true".
3. **Delta:** `CREATE TEMP TABLE delta AS SELECT <columns> FROM servicenow_query('sn', <table>, <query>) WHERE sys_updated_on >=
   <cursor> - <overlap>`, deduplicated on `sys_id` (newest `sys_updated_on` wins). First run: no condition. The server time at the start
   of the scan (the HTTP `Date` of its first answer) is kept.
4. **Left the query:** with a `query`, a `sys_id`-only scan of the same window without the query; records updated in the window that
   are not in the delta left the query and are removed (`left_query`).
5. **Upsert:** `DELETE FROM target USING delta`, then `INSERT INTO target BY NAME SELECT <columns> FROM delta`.
6. **Deletes** (§1.3).
7. **Cursors:** new extraction cursor = `max(old, least(max(delta.sys_updated_on), server time at scan start))`; never `now()` of this
   machine, never lower, never NULL after a load. The audit cursor moves separately.
8. State and a `sync_runs` row (also for failed runs, in a separate transaction after the rollback); COMMIT.

### 1.3 Deleted records

- `deletes := 'auto'` (default): the audit if it is readable, else a comparison. Readable = for the table and its child classes
  (`tablenameIN<class tree>`) since the audit cursor, `X-Total-Count` equals the rows visible. Count > visible rows → hidden: this run
  compares instead (`deletes_by = 'reconcile'`, `note` says why and that a role to read `sys_audit_delete` would make it cheaper).
- `deletes := 'audit'`: the same, but hidden rows are an error with that advice.
- Audit deletes apply only to ids **not in the delta** and are confirmed with one `sys_idIN` query (a record restored or recreated
  with the same `sys_id` stays).
- **Comparison (`reconcile`):** a complete `sys_id`-only scan of the source with the query (every page must arrive; an incomplete scan
  deletes nothing). Ids in the target and not in the source are removed (deleted, or no longer visible: the user's decision); ids in the
  source and not in the target are fetched (`restored`). Guard: a run that would remove more than `max(5 % of the target, 100)` records is
  refused with the numbers and `max_delete := <n>` to allow it. `auto` also compares every `reconcile_every` (default 7 days, NULL never; a parameter since Phase 11), as the
  audit can miss deletes (tables without delete audit, cleanup jobs).
- `deletes := 'none'`.

### 1.4 Tests

Acceptance 5 on the mock and the real instance (tagged records, `query := 'correlation_id=duckdb-sn-test:sync-<run>'`): three runs with
inserts, updates, deletes, a record closed out of a query, and one restored, converge (row-level diff 0). Also: hidden audit → compare;
child-class deletes through the parent table; a field added at runtime (mock) is added and backfilled; columns in a different order;
a late commit inside the overlap; an error mid-run leaves target and state unchanged; Ctrl-C; two runs at once; `full := true`;
refused in a transaction; settings and `TimeZone` follow the caller; DuckLake target when the extension is available.

## 2. Change routes in the flush

`Change` gets a typed route (`table | import_set | ire`, with the staging table or the data source). Each route has its own sub-request
and its own answer decoder:

| | table (Phase 9) | import_set | ire |
|---|---|---|---|
| sub-request | Table API | `POST /api/now/import/<staging>` | `POST /api/now/identifyreconcile?sysparm_data_source=<ds>` |
| client `sys_id` | yes | no | no |
| per batch | many | **one** (the coalesce key is unknown to us) | **one** (identification is unknown to us) |
| applied when | the echo shows the `sys_id` | every transform result is `inserted` or `updated` | `operation` is `INSERT`, `UPDATE` or `NO_CHANGE` |
| lost answer | read back by `sys_id` | stays `unknown`: "check by the coalesce field; do not run it again blindly" | stays `unknown`, same advice |

The Batch API is used for these routes only if the contract test shows it accepts such sub-requests; otherwise each is its own call. A
flush with a governed route stops at the first `unknown` change.

## 3. `import_set` (opt-in)

```sql
ATTACH '' AS snw (TYPE servicenow, SECRET sn, READ_ONLY false, WRITE_ROUTES {'u_imp_*': {'route': 'import_set'}});
INSERT INTO snw.u_imp_duckdb_incident (u_correlation_id, u_short_description, u_caller) VALUES ('PO-4500012345', 'Delivery delayed', 'Beth Anglin');
```

- **HLD amendment:** the route applies to the **staging table**, which the user writes; the transform map owns the mapping (UC-2). The
  HLD's `{'sc_req_item': {'route': 'import_set', 'staging_table': ...}}` form stays "not implemented". A route that matches a table that
  does not extend `sys_import_set_row` is an error when written.
- Without the route, a staging table is written with the Table API as in Phase 9 (unchanged; a regression test pins it). Whether that
  runs the transform on an instance is recorded by a contract test.
- INSERT only; UPDATE and DELETE refused ("import set rows are only inserted; the transform map decides whether a record is created or
  updated"). `sys_*` and `sys_import_*`/`sys_target_*` columns refused.
- **Outcome:** one `servicenow_last_commit()` row per transform result, sharing `seq`: `table_name`/`sys_id` = the staging row,
  **new columns** `target_table`, `target_sys_id`; `transform_status` = `inserted | updated | ignored | skipped | error`. `error` →
  `rejected`; `ignored`/`skipped` → `applied` with `verification = 'unverifiable'`, counted in COMMIT's text ("2 rows were ignored by the
  transform map") and failing COMMIT under `servicenow_strict_writes`. An answer without results → `unknown`.
- 403 names the roles: `import_set_loader`, `import_transformer`.

## 4. `ire`

`WRITE_ROUTES {'cmdb_ci*': {'route': 'ire', 'data_source': 'DuckDB'}}`:

- INSERT → one item `{"className": <table>, "values": {named columns}}`. `className` is the table written; inserting into `cmdb_ci`
  itself is refused (a class is needed).
- **UPDATE** by the row's `sys_id`, with each CI's own class (measured, A-18: IRE updates exactly that CI); an answer with another CI or
  `INSERT` is `unknown`. DELETE refused (retire with an UPDATE through the Table API, documented).
- `operation` `INSERT | UPDATE | NO_CHANGE` → `applied`, `target_sys_id` = `sysId`; `errors[]` → `rejected`; anything else → `unknown`.
  `ire_result` = the item's answer, redacted and at most 4 KB.
- The data source is checked at the first write against `cmdb_ci.discovery_source` (listing the choices when it is missing).

## 5. Objects on the developer instance (approved by the user; nothing out-of-the-box changed)

- Staging table `u_imp_duckdb_incident` (extends `sys_import_set_row`): `u_correlation_id`, `u_short_description`, `u_caller`,
  `u_urgency`; transform map `DuckDB incident` → `incident`, coalesce on `correlation_id`, 1:1 field maps, `u_caller` → `caller_id`
  by display value.
- The choice `DuckDB` of `cmdb_ci.discovery_source`.
- Roles for `svc_duckdb`: `import_set_loader`, `import_transformer`, and the CMDB write role for `cmdb_ci_computer`.
- Test records: incidents tagged `correlation_id = 'duckdb-sn-test:...'`, CIs named `duckdb-sn-test-...`; deleted after each run.

## 6. Contract tests (A-17, A-18, A-25), mock and instance

Import Set API answer shape and multiplicity; the Batch API with import and IRE sub-requests (accepted? in order?); a Table API insert
into a staging table (transforms or not); IRE answer shape, `NO_CHANGE`, and UPDATE by `sys_id` (same CI or not); `X-Total-Count` of
`sys_audit_delete` counts hidden rows (done: yes); a record restored from Deleted Records keeps `sys_id` and its `sys_updated_on`.

## 7. Spike first

On 2.0.1 and 1.5.6: a table function that runs a multi-statement transaction on an internal connection at execution, with settings
copied and the interrupt forwarded; refusal inside an explicit transaction; temp table plus one target writer; DuckLake as target.
