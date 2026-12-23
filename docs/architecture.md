# Architecture

The extension makes a ServiceNow instance a DuckDB catalog. `ATTACH 'acme.service-now.com' AS sn (TYPE servicenow)` gives one schema
whose tables are the instance's tables. DuckDB plans queries as usual; the extension turns scans into Table API requests,
sends the filters that cannot lose rows, stages writes until COMMIT, and offers functions for what is not a table
(encoded queries, aggregates, choice lists, raw REST calls, mirroring, logins).

```
 SQL ──► DuckDB binder/optimizer ──► SnCatalog / SnTable (sn_catalog)
                                         │
             scans ◄──────────────────────┤──────────────────────► writes
   sn_scan (paging, streams, Top-N)       │            sn_write (stage per statement, flush at COMMIT)
   sn_pushdown (exact/superset filters)   │            sn_flush (batches, outcomes, read-back)
   sn_decode (JSON cells → DuckDB values) │            sn_encode (DuckDB values → wire text)
                                          ▼
                     SnClient (sn_http): what a request means for ServiceNow, error texts
                     sn_wire (pool, governors, TLS, proxy)   sn_token (a token per login)
                                          │
                     datazoo-oauth2: requests, retries, throttling, redaction, tokens, TLS
                                          │
                                          ▼
                         ServiceNow Table, Batch, Aggregate, Import Set, IRE APIs
```

## Parts

| Part | Files | What it does |
|---|---|---|
| Catalog | `src/ext/sn_catalog.cpp`, `sn_meta.cpp` | ATTACH options, lazy tables, metadata from `sys_db_object` and `sys_dictionary` (with inheritance), the `sys_id` row id, write routes. |
| Types | `src/pure/sn_types.cpp`, `src/ext/sn_decode.cpp` | ServiceNow types to DuckDB types; references and choices as `STRUCT(value, display, link)`, currency as `STRUCT(amount, currency)`. |
| Scans | `src/ext/sn_scan.cpp`, `src/pure/sn_paging.cpp`, `sn_partition.cpp`, `sn_page_size.cpp` | Keyset paging on `sys_id`, page sizes by the number of fields, `sys_id` ranges for parallel streams, `LIMIT` and Top-N. See [design/parallel-scans.md](design/parallel-scans.md). |
| Filter pushdown | `src/pure/sn_pushdown.cpp`, `sn_encoded_query.cpp`, `src/ext/sn_optimizer.cpp` | DuckDB filters to encoded queries. A filter is sent as exact (DuckDB does not check it again), as a safe superset (sent, and DuckDB keeps and re-checks it), or not at all (DuckDB filters locally); a sent filter never loses rows. Encoded-query parsing for `servicenow_query`. |
| Aggregates | `src/ext/sn_aggregate.cpp` | `servicenow_aggregate` and the opt-in optimizer rule. See [design/aggregates-topn.md](design/aggregates-topn.md). |
| HTTP library | `datazoo-oauth2/` (DataZoo's shared library; [its design](https://github.com/DataZooDE/datazoo-http/blob/main/docs/design/http-core.md)) | One request until it is answered or given up (`Exchange`), its connection (`HttplibTransport`, `ConnectionPool`), throttling across streams (`Governor`), redaction, tokens (`TokenStore` and the grants), the listener of a browser login. |
| HTTP | `src/ext/sn_http.cpp`, `sn_wire.cpp`, `src/pure/sn_proxy.cpp`, `sn_url.cpp`, `sn_error.cpp`, `sn_result.cpp` | `SnClient`: which requests may be repeated, pages that are too heavy, error texts that say what to do. `Wire`: the pool, one governor per instance and the TLS set-ups of the process; reads the CA file, the client certificate and `HTTPS_PROXY`. |
| Logins | `src/ext/sn_secret.cpp`, `sn_token.cpp`, `sn_login.cpp`, `src/pure/sn_oauth.cpp` | Secret providers (basic, client credentials, authorization code, JWT bearer, mTLS), the token of each, the JWT assertion, writing back rotated refresh tokens, `servicenow_login`. See [design/logins.md](design/logins.md). |
| Writes | `src/ext/sn_write.cpp`, `src/pure/sn_flush.cpp`, `sn_encode.cpp` | Staging, the transaction manager, batching, outcomes and read-back; import-set and IRE routes. See [design/writes.md](design/writes.md). |
| History | `src/ext/sn_history.cpp` | `servicenow_history`: `sys_audit` rows, checked against the records and fields the user may read. |
| Attachments, text | `src/ext/sn_attachment.cpp`, `src/ext/sn_text.cpp`, `src/pure/sn_html.cpp` | `servicenow_attachment_content` (through `SnClient::Download`), `servicenow_html_text`. |
| Internal SQL | `src/ext/sn_internal.cpp` | The connection that sync and history run their SQL on, and the chunked id check they share. |
| Mirror | `src/ext/sn_sync.cpp` | `servicenow_sync`: incremental copies into any attached database. See [design/mirror-governed-writes.md](design/mirror-governed-writes.md). |
| Functions | `src/ext/sn_functions.cpp`, `sn_ping.cpp`, `sn_fields.cpp` | `servicenow_query`, `servicenow_choices`, `servicenow_request`, `servicenow_last_commit`, `servicenow_ping`, `servicenow_describe`; `servicenow_refresh_metadata` and `servicenow_attach_writable` live in `sn_catalog.cpp`, `servicenow_conversion_failures` in `sn_scan.cpp`. |
| Telemetry | `src/ext/sn_telemetry.cpp`, `posthog-telemetry/` | The events when the extension loads, as the README describes; `DATAZOO_DISABLE_TELEMETRY=1` prevents them. |

Code under `src/pure` has no DuckDB dependency and is unit-tested with Catch2 (`test/cpp`). Code under `src/ext` uses DuckDB's
API; it builds against DuckDB 2.0 and 1.5 through the `duckdb-compat` shims.

## Tests

| Suite | Where | Against |
|---|---|---|
| Unit tests | `test/cpp` | pure code |
| SQL tests | `test/sql/mock`, `test/sql/stories` | the mock (`mock/`), a Flask server that behaves like ServiceNow as measured |
| Contract tests | `mock/contract` | the mock and a real instance; [assumptions.md](assumptions.md) lists what they pin down |
| End to end | `mock/e2e`, `scripts/smoke_loadable.sh`, `scripts/stock_ducklake.sh` | a stock DuckDB CLI: TLS, proxies, signals, logins; the mirror into DuckLake |
| README | `scripts/run_readme.py` | every SQL block of the README, in a stock CLI against the mock |
| Instance | `test/sql/pdi`, `test/sql/stories` | a real ServiceNow developer instance, with tagged test records that are deleted again |

[admin-setup.md](admin-setup.md) is for the ServiceNow administrator; [decisions.md](decisions.md) lists the design decisions and their reasons; [perf.md](perf.md) the measured performance;
[spikes.md](spikes.md) what was checked in DuckDB's source before building on it.
