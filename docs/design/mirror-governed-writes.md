# The mirror (`servicenow_sync`) and governed writes (`import_set`, `ire`)

`servicenow_sync` keeps a copy of a ServiceNow table, or a filtered part of it, in a table of any attached DuckDB database
(a local file or DuckLake). Each run reads only the records changed since the last run, applies them by `sys_id`, and
removes deleted records, found through the delete audit or by comparing keys. Governed writes send INSERTs through an
import set or the Identification and Reconciliation Engine (IRE) instead of the Table API, so the customer's transform
maps and CMDB identification rules stay in charge of the mapping.

Typical uses: orders from SAP become incidents or requests through a transform map that the ServiceNow team owns (import
set), and CMDB corrections from SAP fixed assets go through IRE, so identification, reconciliation precedence and
de-duplication stay with ServiceNow.

## What the instance showed *(read-only probes on a developer instance)*

- `sys_audit_delete`: `X-Total-Count` 707 for `tablename=incident`, **0 rows visible** to the test user. The count is
  taken before row ACLs, so "count > 0, nothing visible" proves that the rows are hidden.
- Staging tables exist (they extend `sys_import_set_row`); transform maps are not readable without import roles.
- IRE data sources are the choices of `cmdb_ci.discovery_source`.

## 1. Mirror: `servicenow_sync`

```sql
CALL servicenow_sync('sn', 'incident', target := 'lake.main.incident', query := 'active=true',
                     fields := ['number', 'state', 'assigned_to'], deletes := 'auto', overlap := INTERVAL 1 HOUR);
```

One result row per successful run: `run_id`, `target`, `mode` (`full | incremental`), `rows_read`, `inserted`, `updated`,
`unchanged`, `left_query`, `deleted`, `restored`, `deletes_by` (`audit | reconcile | none`), `watermark`, `duration`
(INTERVAL), `conversion_failures`, `note`. A failed run raises an error. A run that fails after claiming the target is recorded
in `_servicenow.sync_runs` with `committed` false and its `error`, best-effort; a run refused before (binding, metadata)
leaves no row, so callers check the error or the exit status.

Other parameters: `full` (load anew), `max_delete` (§1.3), `reconcile_every` (§1.3). The default overlap is 1 hour; a
negative overlap is refused.

### 1.1 Execution

- **Refused inside an explicit transaction** ("servicenow_sync commits on its own; run it outside BEGIN ... COMMIT") and
  for a target in a ServiceNow catalog. All work happens at execution (never at bind, so EXPLAIN and PREPARE do nothing),
  exactly once.
- It runs SQL on an **internal connection** of the same database: `servicenow_*` settings and `TimeZone` are copied from
  the caller, the caller's interrupt is forwarded (the internal query runs through a pending query that checks it), and
  conversion failures are counted into the result row.
- **One transaction on the target.** Reading the ServiceNow catalog in it is allowed (spike S-2); the delta lives in a
  temporary table. Any error rolls the whole run back. `sync_runs` says whether a run committed. On DuckLake a run
  makes two snapshots: the claim of the target (below), then everything the run changed. A failed run leaves the mirror
  unchanged.
- **Concurrent runs:** the state row is claimed first in a short transaction of its own (`run_id`, compare-and-set on a
  lock column with a stale timeout). `target` is the primary key of `sync_state` where the target database supports keys,
  and the state is read inside the claim. A second run on the same target fails with "another servicenow_sync of <target>
  is running since ...". The run's transaction starts inside the reach of the cleanup, so Ctrl-C right after the claim
  does not leave the target locked.
- State tables live in the target database, schema `_servicenow` (`sync_state`, `sync_runs`), created on first use.
  Identifiers are quoted, values bound. Target names are compared without regard to case.

### 1.2 One run

1. **State** for the target: instance, user, table, query, fields, generation, extraction cursor, audit cursor, last
   reconcile, the column list. A state for another instance, user, table, query or field list is an error showing both
   sides, unless `full := true`. The user is the login's principal (see `logins.md`), so one mirror never mixes the visibility of two users.
   `full := true` drops the target and the state and loads anew (generation + 1). A target that is missing or empty while
   the state has a cursor → full load. An existing table without a state is not adopted, and `full := true` refuses to
   drop it.
2. **Schema** by name: the target has `sys_id`, `sys_updated_on` and the requested columns, with the live table's types
   (STRUCTs as `sn.<table>`). A field added in ServiceNow and requested (no `fields`: all) → `ALTER TABLE ADD COLUMN` and a
   **backfill** of that column in the same run. A field dropped in ServiceNow keeps its column (NULL from now on, said in
   `note`). A changed type fails, target and state unchanged, with "re-create it with full := true".
3. **Delta:** `CREATE TEMP TABLE delta AS SELECT <columns> FROM servicenow_query('sn', <table>, <query>) WHERE
   sys_updated_on >= <cursor> - <overlap>`, deduplicated on `sys_id` (newest `sys_updated_on` wins). First run: no
   condition. The server time at the start of the scan (the HTTP `Date` of its first answer) is kept.
4. **Left the query:** with a `query`, a `sys_id`-only scan of the same window without the query; records updated in the
   window that are not in the delta, and that the query no longer matches when asked again, left the query.
5. **Removals** (records that left the query, and deletes, §1.3) are all found first, confirmed, and then checked together
   against the guard (§1.3), measured against the size of the target before the run.
6. **Upsert:** `DELETE FROM target USING delta`, then `INSERT INTO target BY NAME SELECT <columns> FROM delta`; then the
   removals.
7. **Cursors:** new extraction cursor = `max(old, least(max(delta.sys_updated_on), server time at scan start))`. It is
   never `now()` of this machine, never lower than before, never NULL after a load. One future-dated record therefore
   cannot stop the mirror. The audit cursor moves separately.
8. State and a `sync_runs` row (also for runs that fail after the claim, best-effort, in a separate transaction after the rollback); COMMIT.

### 1.3 Deleted records

- `deletes := 'auto'` (default): the audit if it is readable, else a comparison. Readable means: the request for
  `sys_audit_delete` since the audit cursor (minus the overlap) is answered 200 with a count, and `X-Total-Count` equals
  the rows visible. Any other answer, or count > visible rows (hidden), makes this run compare instead
  (`deletes_by = 'reconcile'`). `note` says why, and that read access to `sys_audit_delete` would make runs cheaper.
- `deletes := 'audit'`: the same, but an unreadable audit is an error with that advice.
- The audit is not filtered by table. All `sys_audit_delete` rows of the window are matched by `sys_id` with the mirror.
  This is exact for child classes and bounded by the window; a filter by the class tree of a table such as `task` would
  not fit into a URL. Audit deletes apply only to ids **not in the delta**, and are confirmed with one `sys_idIN` query: a
  record restored or recreated with the same `sys_id` stays.
- **Comparison (`reconcile`):** a complete `sys_id`-only scan of the source with the query (every page must arrive; an
  incomplete scan deletes nothing). Ids in the target and not in the source are removed: deleted, or no longer visible to
  the user. Ids in the source and not in the target are fetched (`restored`).
- **Guard:** a run that would remove more than `max(5 % of the target, 100)` records is refused with the numbers and
  `max_delete := <n>` to allow it.
- `auto` also compares every `reconcile_every` (default 7 days; NULL never compares by schedule; 0 compares on every run;
  negative is refused), because the audit can miss deletes (tables without delete audit, cleanup jobs). `deletes :=
  'reconcile'` always compares, and an unreadable audit still falls back to a comparison.
- `deletes := 'none'`.

### 1.4 Tests

On the mock and on a developer instance (tagged records, `query := 'correlation_id=duckdb-sn-test:sync-<run>'`): three
incremental runs with inserts, updates, deletes, a record closed out of a query, and one restored, converge to the source
(row-level diff 0). Also: hidden audit → compare; child-class deletes through the parent table; a field added at runtime
(mock) is added and backfilled; columns in a different order; a late commit inside the overlap; an error mid-run leaves
target and state unchanged; Ctrl-C; two runs at once, also two first runs; `full := true`; refused in a transaction;
settings and `TimeZone` follow the caller; `reconcile_every`.

DuckLake as a target is tested in the stock DuckDB CLI (`scripts/stock_ducklake.sh`, run by `smoke_loadable.sh`): two
snapshots per run, the state tables inside the lake, a failed run leaves the mirror unchanged. It is not a sqllogictest:
the released `ducklake` binary crashes inside DuckDB's test runner (in `BindDuckLakeScan`, called from the binder that the
loadable extension carries for its internal connection), but not in the stock CLI or the Python client of the same DuckDB
version.

## 2. Change routes in the flush

`Change` has a typed route (`table | import_set | ire`, with the staging table or the data source). Each route has its own
sub-request and its own answer decoder:

| | table (`writes.md`) | import_set | ire |
|---|---|---|---|
| sub-request | Table API | `POST /api/now/import/<staging>` | `POST /api/now/identifyreconcile?sysparm_data_source=<ds>` |
| client `sys_id` | yes | no | no |
| per batch | many | **one** (the coalesce key is unknown to us) | **one** (identification is unknown to us) |
| applied when | the echo shows the `sys_id` | no transform result is `error` (§3) | `operation` is `INSERT`, `UPDATE` or `NO_CHANGE` |
| lost answer | read back by `sys_id` | stays `unknown`: "check by the coalesce field before running it again" | stays `unknown`: "check by the identifying fields before running it again" |

Governed changes go through the Batch API, one change per batch call; the instance accepts both kinds of sub-request
(A-17, A-18). A flush with a governed route stops at the first `unknown` change.

## 3. `import_set` (opt-in)

```sql
ATTACH 'acme.service-now.com' AS snw (TYPE servicenow, READ_ONLY false, WRITE_ROUTES {'u_imp_*': {'route': 'import_set'}});
INSERT INTO snw.u_imp_duckdb_incident (u_correlation_id, u_short_description, u_caller) VALUES ('PO-4500012345', 'Delivery delayed', 'Beth Anglin');
```

- The route applies to the **staging table**, which the user writes; the transform map owns the mapping to the target
  table. A route that matches a table that does not extend `sys_import_set_row` is an error when written ("write the
  staging table, for example INSERT INTO <catalog>.u_imp_...").
- Without the route, a staging table is written with the Table API like any other table.
- INSERT only; UPDATE and DELETE are refused ("import set rows are only inserted; the transform map decides whether a record
  is created or updated"). `sys_*` and `sys_import_*`/`sys_target_*` columns are refused.
- **Outcome:** one `servicenow_last_commit()` row per change. `table_name`/`sys_id` are the staging row;
  `transform_status` lists the status of every transform result (`inserted | updated | ignored | skipped | error`);
  `target_table` and `target_sys_id` name the first record a transform map inserted or updated.
  - only `error` results → `rejected`, with each map's message;
  - `error` together with `inserted` or `updated` → `unknown`: the transform maps applied it in part; check by the
    coalesce field;
  - no `error` → `applied`, with `verification = 'unverifiable'`. If every result is `ignored` or `skipped`, the row says
    that the transform map wrote nothing, and under `servicenow_strict_writes` COMMIT fails ("The transform map ignored or
    skipped 2 of 5 rows; nothing was written for them.");
  - an answer without results, or with a status not listed above → `unknown`; the flush stops.
- A 403 names the roles: `import_set_loader`, `import_transformer`.

## 4. `ire`

`WRITE_ROUTES {'cmdb_ci*': {'route': 'ire', 'data_source': 'DuckDB'}}`:

- INSERT → one item `{"className": <table>, "values": {named columns}}`. `className` is the table written; inserting into
  `cmdb_ci` itself is refused (a class is needed).
- **UPDATE** by the row's `sys_id`, with each CI's own class, looked up first (not the class of the table selected
  through). Measured (A-18): IRE updates exactly the CI with the given `sys_id`. An answer with another CI or `INSERT` is
  `unknown`.
- DELETE is refused. The error says to retire the CI instead (`UPDATE ... SET install_status = {'value': '7'}`), through an
  ATTACH without the route if IRE should not decide.
- The route needs a `data_source`.
- `operation` `INSERT | UPDATE | NO_CHANGE` → `applied`, `target_sys_id` = `sysId`; `errors[]` → `rejected`; anything
  else → `unknown`. `ire_result` = the item's answer, redacted; above 4 KB it is replaced by a short JSON stub with
  `className`, `operation` and `sysId`.
- The data source is checked at the first write against `cmdb_ci.discovery_source` (listing the choices when it is
  missing) and is URL-encoded.

## 5. Test setup on a developer instance

The tests need these objects; nothing out of the box is changed:

- Staging table `u_imp_duckdb_incident` (extends `sys_import_set_row`): `u_correlation_id`, `u_short_description`,
  `u_caller`, `u_urgency`; transform map `DuckDB incident` → `incident`, coalesce on `correlation_id`, 1:1 field maps,
  `u_caller` → `caller_id` by display value.
- The choice `DuckDB` of `cmdb_ci.discovery_source`.
- Roles for the service account (for example `svc_duckdb`): `import_set_loader`, `import_transformer`, the CMDB write role
  for `cmdb_ci_computer`, and a role `duckdb_audit_reader` with one read ACL on `sys_audit_delete`, so that the audit path
  is tested too (A-28).
- Test records: incidents tagged `correlation_id = 'duckdb-sn-test:...'`, CIs named `duckdb-sn-test-...`; deleted after
  each run.

## 6. Contract tests (A-17, A-18), mock and instance

`mock/contract/test_governed_routes.py`: the Import Set API transforms at once, answers per transform map (`status`, target
`sys_id`) and coalesces; import and IRE sub-requests through the Batch API; IRE answer shape, `NO_CHANGE`, and UPDATE by
`sys_id`; IRE without identifiers (`MISSING_MATCHING_ATTRIBUTES`, `ABANDONED`). `X-Total-Count` of `sys_audit_delete`
counts hidden rows.

## 7. Spike

On DuckDB 2.0.1 and 1.5.6: a table function that runs a multi-statement transaction on an internal connection at
execution, with settings copied and the interrupt forwarded; refusal inside an explicit transaction; a temporary table plus
one target writer; DuckLake as target.
