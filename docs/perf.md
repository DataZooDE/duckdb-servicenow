# Scan throughput

## On the mock

`scripts/perf_scan.sh`: the shipped artifact in a stock DuckDB 2.0.1 CLI, a synthetic 5-column table on the mock, injected
latency per request. Every run checks the row count, distinct `sys_id`s and a checksum. The mock renders pages on one core
(about 22 ms per 1000 rows), so it is a lower bound for an instance and only shows stream scaling when the latency
dominates.

| Build | Streams | Rows | Page | Latency | Rows/s | Checksum |
|---|---|---|---|---|---|---|
| `81f822d` (one stream only) | 1 | 1,000,000 | 1000 | 200 ms | **4,453** | 500157532296 |
| `81f822d` (one stream only) | 1 | 200,000 | 1000 | 0 ms | 44,334 | 99924861281 |
| calculated page size | 1 | 200,000 | NULL (4,000) | 200 ms | 13,058 | 99924861281 |
| parallel scans | 1 | 1,000,000 | 1000 | 200 ms | 4,465 | 500157532296 |
| parallel scans | 2 (default) | 1,000,000 | 1000 | 200 ms | 8,496 | 500157532296 |
| parallel scans | 4 | 1,000,000 | 1000 | 200 ms | **16,971** | 500157532296 |

Peak memory with 1, 2 and 4 streams: 185, 189 and 201 MB.
Peak memory of the client in the runs over 200,000 rows: 181 MB with pages of 1000, 161 MB with calculated ones.

**Target of parallel scans, met:** at least 3 × 4,453 = 13,359 rows/s with 4 streams at 200 ms latency
(`docs/design/parallel-scans.md`). Machine: AMD Ryzen 9 3950X, mock and client on the same host.

## Current, on a real instance (2026-12-08, build `051bc41`)

`scripts/perf_pdi.sh` (read-only): a ServiceNow developer instance with about 6,800 tables, DuckDB 2.0.1, seconds per
fresh CLI session (LOAD, CREATE SECRET and ATTACH included, about 0.8 s). The instance's speed varies over a day; repeated
runs differ by tenths of a second, a few cases by more (noted).

| Action | Query | Seconds |
|---|---|---|
| attach | `SELECT 1` | 0.8 |
| first query | `SELECT count(*) FROM sn.incident WHERE active` | 1.6 |
| `LIMIT 10` | `SELECT number, short_description FROM sn.incident LIMIT 10` | 1.4 |
| `SELECT *` on a wide table | `SELECT * FROM sn.cmdb_ci_server LIMIT 10` | 1.8–2.1 |
| typo in a local table | `SELECT * FROM local_tabel` | 0.7 |
| typo in a ServiceNow table | `SELECT * FROM sn.incidnet` | 1.1 |
| `SHOW TABLES` | all names (the listing itself, two requests at once: 1.4–1.5 s) | 2.4–2.7 |
| scan 20,348 rows, 4 fields | `count(DISTINCT sys_id), count(name), count(element), count("value")` on `sys_choice` | 5.5 |
| the 10 newest of 134k rows | `ORDER BY sys_updated_on DESC LIMIT 10` on `sys_dictionary` | 3.2–7.5 (68.6 without pushdown) |
| assets of one person | `assigned_to.display = '...'` on `alm_asset` (2,817 rows) | 2.0–2.5 (3.6 without pushdown) |
| cost per status | `servicenow_aggregate` on `alm_asset` | 1.6 (3.1 from the records in SQL) |
| large scan, 1 / 2 / 4 streams | `count(DISTINCT sys_id)` and 4 more columns of `sys_dictionary`, 134,094 rows | 193 / 103 / 56 |

The same 134k rows without `count(DISTINCT ...)` (so no display values are read): 40.5 s with four streams.

Realistic sessions (`scripts/usecases_pdi.sh`, the same instance): typical desk and dashboard queries 1.4–1.7 s, the join of
incidents with the caller's department 2.4 s, all incident fields to Parquet 2.5 s, the mirror's first run 2.7 s and a run
with nothing changed 1.9–2.6 s, 50 inserts 10.8 s, updates 6.3 s, deletes 14.1 s (the instance runs its business rules for
each record; the extension sends them in statement order).

## History: what a user does first, on a real instance (2026-12-04)

`scripts/perf_pdi.sh` (read-only): a ServiceNow developer instance with 6,784 tables, DuckDB 2.0.1, seconds per fresh CLI
session. Each column adds one optimization to the one on its left.

| Action | before | connections reused | two metadata requests | names only | pages that fit |
|---|---|---|---|---|---|
| attach | 0.8 | 0.7 | 0.7 | 1.0 | 0.7 |
| first query, `count(*)` on `incident` | 7.6 | 2.7 | 1.8 | 1.9 | 1.8 |
| `LIMIT 10` on `incident` | 7.5 | 2.3 | 1.6 | 1.8 | 1.6 |
| `SELECT * … LIMIT 10` on `cmdb_ci_server` | 14.5 | 5.5 | 3.1 | 3.9 | 3.1 |
| typo in a local table | 14.8 | 5.6 | 3.5 | **0.9** (the attach) | 0.7 |
| typo in a ServiceNow table | 15.4 | 6.3 | 3.9 | 3.7 | 3.5 |
| `SHOW TABLES` | > 240 | > 60 | > 45 | **4.1** | 5.7 |
| scan 20,342 rows, 4 fields | 43.2 | 12.2 | 12.0 | 14.0 | **8.8** |

Single runs; repeated runs differ by some tenths of a second.

**Aggregates, Top-N and `.display` filters** (same instance, seconds; "without" is `SET servicenow_pushdown = false`, or
reading the records; see `docs/design/aggregates-topn.md`):

| Question | without | with |
|---|---|---|
| the 10 newest of 134,088 rows (`ORDER BY sys_updated_on DESC LIMIT 10`) | 86 | **5.0** |
| assets of one person, `assigned_to.display = '...'`, of 2,817 | 4.1 | 2.5 |
| number and cost of assets per status (`servicenow_aggregate`) | 4.1 | 1.5 |

Each time includes attaching and reading the table's columns (about 1.5 s).

**Cost of a page on the same instance:** one request for 1,000 rows of `cmdb_ci`, sent directly: 0.3 s with `sys_id` only,
1.0 s with 5 fields, 5.9 s with all fields, 10.2 s with all fields and `sysparm_display_value=all` (what reading `.display`
and `.value` sends).

**Large scan on the same instance (2026-12-04):** 134,088 rows of `sys_dictionary`, 5 fields: 229 s with one stream, 116 s with two
(the default), 62 s with four. The same counts each time, no 429.
