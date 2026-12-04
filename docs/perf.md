# Scan throughput

`scripts/perf_scan.sh`: the shipped artifact in a stock DuckDB 2.0.1 CLI, a synthetic 5-column table on
the mock, injected latency per request. Every run checks the row count, distinct `sys_id`s and a
checksum. The mock renders pages on one core (about 22 ms per 1000 rows), so it is a lower bound for an
instance and only shows stream scaling when the latency dominates.

| Date | Commit | Streams | Rows | Page | Latency | Rows/s | Checksum |
|---|---|---|---|---|---|---|---|
| 2026-12-04 | `81f822d` | 1 (before Phase 6) | 1,000,000 | 1000 | 200 ms | **4,453** | 500157532296 |
| 2026-12-04 | `81f822d` | 1 (before Phase 6) | 200,000 | 1000 | 0 ms | 44,334 | 99924861281 |

**Phase 6 target:** at least 3 × 4,453 = 13,359 rows/s with 4 streams at 200 ms latency (BRD acceptance 2).
Machine: AMD Ryzen 9 3950X, mock and client on the same host.

## What a user does first, on a real instance

`scripts/perf_pdi.sh` (read-only): a developer instance with 6,784 tables, DuckDB 2.0.1, seconds per fresh CLI session.

| Action | before | connections reused | two metadata requests | names only |
|---|---|---|---|---|
| attach | 0.8 | 0.7 | 0.7 | 1.0 |
| first query, `count(*)` on `incident` | 7.6 | 2.7 | 1.8 | 1.9 |
| `LIMIT 10` on `incident` | 7.5 | 2.3 | 1.6 | 1.8 |
| `SELECT * … LIMIT 10` on `cmdb_ci_server` | 14.5 | 5.5 | 3.1 | 3.9 |
| typo in a local table | 14.8 | 5.6 | 3.5 | **0.9** (the attach) |
| typo in a ServiceNow table | 15.4 | 6.3 | 3.9 | 3.7 |
| `SHOW TABLES` | > 240 | > 60 | > 45 | **4.1** |
| scan 20,342 rows, 4 fields | 43.2 | 12.2 | 12.0 | 14.0 |

Single runs on 2026-12-04; repeated runs differ by some tenths of a second.
