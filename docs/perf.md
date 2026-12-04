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
