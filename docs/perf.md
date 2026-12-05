# Scan throughput

`scripts/perf_scan.sh`: the shipped artifact in a stock DuckDB 2.0.1 CLI, a synthetic 5-column table on
the mock, injected latency per request. Every run checks the row count, distinct `sys_id`s and a
checksum. The mock renders pages on one core (about 22 ms per 1000 rows), so it is a lower bound for an
instance and only shows stream scaling when the latency dominates.

| Date | Commit | Streams | Rows | Page | Latency | Rows/s | Checksum |
|---|---|---|---|---|---|---|---|
| 2026-12-04 | `81f822d` | 1 (before Phase 6) | 1,000,000 | 1000 | 200 ms | **4,453** | 500157532296 |
| 2026-12-04 | `81f822d` | 1 (before Phase 6) | 200,000 | 1000 | 0 ms | 44,334 | 99924861281 |
| 2026-12-04 | calculated pages | 1 | 200,000 | NULL (4,000) | 200 ms | 13,058 | 99924861281 |
| 2026-12-04 | Phase 6 | 1 | 1,000,000 | 1000 | 200 ms | 4,465 | 500157532296 |
| 2026-12-04 | Phase 6 | 2 (default) | 1,000,000 | 1000 | 200 ms | 8,496 | 500157532296 |
| 2026-12-04 | Phase 6 | 4 | 1,000,000 | 1000 | 200 ms | **16,971** | 500157532296 |

Peak memory with 1, 2 and 4 streams: 185, 189 and 201 MB.
Peak memory of the client in the runs over 200,000 rows: 181 MB with pages of 1000, 161 MB with calculated ones.

**Phase 6 target, met:** at least 3 × 4,453 = 13,359 rows/s with 4 streams at 200 ms latency (BRD acceptance 2).
Machine: AMD Ryzen 9 3950X, mock and client on the same host.

## What a user does first, on a real instance

`scripts/perf_pdi.sh` (read-only): a developer instance with 6,784 tables, DuckDB 2.0.1, seconds per fresh CLI session.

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

Single runs on 2026-12-04; repeated runs differ by some tenths of a second.

**Phase 7** (2026-12-05, same instance; "without" is `SET servicenow_pushdown = false`, or reading the records):

| Question | without | with |
|---|---|---|
| the 10 newest of 134,088 rows (`ORDER BY sys_updated_on DESC LIMIT 10`) | 86 | **5.0** |
| assets of one person, `assigned_to.display = '...'`, of 2,817 | 4.1 | 2.5 |
| number and cost of assets per status (`servicenow_aggregate`) | 4.1 | 1.5 |

Each time includes attaching and reading the table's columns (about 1.5 s).

**Cost of a page on the same instance:** one request for 1,000 rows of `cmdb_ci`, sent directly: 0.3 s with `sys_id` only, 1.0 s
with 5 fields, 5.9 s with all fields, 10.2 s with all fields and `sysparm_display_value=all` (what reading `.display` and
`.value` sends).

**Large scan on the same instance:** 134,088 rows of `sys_dictionary`, 5 fields: 229 s with one stream, 116 s with two (the
default), 62 s with four. The same counts each time, no 429.
