# Design decisions

The decisions that shape how the extension behaves, and why. Each was tested; most were found by a test that failed first, or
measured on a ServiceNow developer instance. Details of each feature are in [`design/`](design); how the parts fit together is
in [architecture.md](architecture.md).

## Reading

| Decision | Why |
|---|---|
| A page shorter than requested does not end a scan. Every page asks for the total of what is left (`X-Total-Count`, hidden records included); the scan ends when a page brings all of it, otherwise on an empty page. `sysparm_offset` is used only to step over pages whose rows are all hidden (those pages are read without a count). | Instances may cap `sysparm_limit`, and row-level ACLs hide records after the limit is applied: ending on a short page loses rows silently. The count costs 0 to 30 ms on an instance, the one more request it saves about 0.2 s (measured on 160,000 rows). |
| Every Table API read sends `sysparm_suppress_pagination_header=true`; paging never uses the `Link` header. | Measured: the instance builds that header from the whole URL three times and answers a counted page of a query longer than about 2,350 bytes with 400 "Pagination not supported". The count is unaffected. |
| Display values are asked for only where a query reads a `.display` member; `count(x)` and `x IS [NOT] NULL` on a reference or choice read `x.value` instead of the whole struct, and the page size counts only the fields whose display is read. | A display value costs about twice a value on the instance and halves the page. The struct is NULL exactly when its value is empty, so the answers do not change. |
| Catalogs of one login in one process share table metadata (a reading and a writing ATTACH load each table once); `servicenow_refresh_metadata` reloads it for all of them: one table and those that extend it, or everything including the list of names. Authorization-code catalogs share only within one secret. | Loading a table's metadata costs two requests; the same principal sees the same tables and fields. A mirror run refreshes its table, which must not make every other table load again. |
| Keyset paging on `sys_id`, never offset paging. | Offsets skip or repeat rows when records change during a scan, and get slower the further they go. |
| A filter is sent as exact (the instance gives exactly DuckDB's answer; DuckDB does not check it again), as a safe superset (the instance may return more, never fewer: DuckDB keeps and re-checks the predicate), or not at all (DuckDB filters locally). | A pushed filter that matches differently (case, empty values, time zones, choice labels) returns wrong rows without an error. Each operator and type was measured. |
| `NULL` and any value containing `javascript:` is never sent as a literal. | The instance interprets both: one loses rows, the other runs script from a SQL string. |
| A filter or field list longer than its share of an 8 KB URL is not sent. | Long `IN` lists and `SELECT *` on wide tables fail with 414. The result is the same, with more transfer. |
| Columns are read when a table is first used; `SHOW TABLES` lists names only, with one `__` column of type UNKNOWN for unused tables. All names are read as two halves of the `sys_id`s at once, unless `servicenow_max_streams` is 1. | Loading the dictionary of 6,800 tables takes minutes. One listing request takes 2.2 to 2.7 s, two halves at once 1.4 to 1.5 s (measured). Queries and `DESCRIBE` are always complete. |
| A typo in a ServiceNow table name asks for the names that start with its first letter, also those `INCLUDE` does not list (they can be queried); a typo in the first letter gets no hint. | All names cost two seconds for a hint. |
| Table metadata lives for `servicenow_metadata_ttl` (one hour); `servicenow_refresh_metadata` reloads it at once. Replaced entries live until DETACH. | A query that started with the old columns must finish with them. |
| Choice fields are those with `choice` 1 or 3 in the dictionary; `sys_class_name` stays text. | `sys_choice` also holds suggestions, and not every user may read it. |
| Two streams by default (`servicenow_max_streams`), split by `sys_id` ranges; fewer when the instance throttles or slows down. | ServiceNow spends its time per cell, not per byte, and processes requests that share a session one after the other. More streams load the instance for other users. |
| Requests, retries, the connection pool, throttling, tokens and the login listener are DataZoo's shared library (`datazoo-oauth2/`). The extension keeps what is ServiceNow's: which answer means what, the texts, the JWT grant. | The rules that took longest to get right exist once, with tests that need no instance. |
| A broken connection never ends the host program with SIGPIPE, and the process's own setting is not touched (the library's transport sees to it; `mock/e2e/test_broken_tls.py`). | OpenSSL writes without `MSG_NOSIGNAL`: a TLS connection that broke, or was cancelled, ended the DuckDB CLI. `duckdb -c ... \| head` must still end as before. |
| Connections are pooled per login, CA, client certificate and proxy; no cookie is kept. A client credentials token comes over the connection that its requests use next. | A new TLS connection costs about 0.34 s; a shared session cookie serializes parallel requests on the instance. |
| Failed connections are reported in httplib's words ("Could not establish connection"), and answers are asked for uncompressed. | The library has better words and can do gzip. Both would change what users and `servicenow_request` see, so they are decisions of their own. |
| No `count(*)` on the server by default; aggregates are pushed only through `servicenow_aggregate` or the opt-in optimizer rule. | The Aggregate API counts records the user may not read. |
| Top-N (`ORDER BY ... LIMIT n`) is pushed for integers and date-times only, and the first page must prove the bound; otherwise the normal scan runs. | A bound found before the scan can be stale; decimals can tie as doubles. |
| `ref.value = '<text with a space>'` on a reference is refused with the fix (`ref.display`), before anything is sent; `servicenow_check_reference_values = false` allows it. | A reference's value is a `sys_id`, which never holds a space: the filter would silently return nothing. Values without a space can be keys (`sys_scope` has `global`), so they pass. |
| A condition on a field the user may not read fails the whole query with a 403 that names the condition. | Measured: the instance refuses the request. Where rights hide a field in some records only, a pushed condition uses the stored value, so a returned row can show NULL in that column (documented in the README). |
| A value that does not decode reads as NULL and is listed by `servicenow_conversion_failures()`; it is not an error. | ServiceNow stores these fields in typed columns, so such values point to a gap in the decoder. Refusing `IS NULL` filters would transfer whole tables. |
| Catalog scans refuse to be serialized. | DuckDB compares plans by serializing them; on 1.5 two different ServiceNow scans were merged and one query returned the other's rows. |
| `enable_external_access = false` blocks every request, also of catalogs attached before. | The extension must not bypass DuckDB's sandbox. |

## Encoded queries and the REST API

| Decision | Why |
|---|---|
| `servicenow_query(catalog, table, encoded_query)` returns the table's columns and runs on the table's scan; every condition of our own goes into each `^NQ` group. `ORDERBY` and `GROUPBY` in it are dropped. | Measured: a condition at the end of an encoded query belongs to the last `^NQ` group only. *Copy query* on a list adds `ORDERBY`, which does not change which records match. |
| The encoded query is normalized once: no empty terms, no `EQ`, no leading `NQ`; a bare `NQ` is an error. | Measured: `a^^b` makes `^` part of the value of `a`, so a trailing `^` would have glued the scan's own conditions to the last value. |
| `servicenow_request` accepts only paths under `/api/` without `..`, `;`, `//`, encoded dots or slashes; methods other than GET need `READ_ONLY false`, DELETE also `ALLOW_DELETE true`, and so does any POST whose body holds a `DELETE` in `rest_requests`, whatever its path. An error status is a row, not an exception. | It is an escape hatch, so it must not reach other parts of the instance or write by accident. |
| A request is retried after a dropped connection or a 5xx only when it is a read; a write only after a 429. | Whether a write arrived is unknown; after a 429 it did not run. |

## Writes

| Decision | Why |
|---|---|
| `INSERT`, `UPDATE` and `DELETE` are staged in the transaction and sent at COMMIT through the Batch API. | A ServiceNow write cannot be rolled back; sending at COMMIT keeps `ROLLBACK` meaningful and needs few requests. |
| Only the columns a statement names are sent; an explicit NULL clears a field. | Sending every column would overwrite the instance's defaults and business rules. |
| Each change gets an outcome in `servicenow_last_commit()`: `applied`, `rejected`, `skipped` or `unknown`. A batch whose answer was lost is `unknown`, never "not sent"; unknown inserts and deletes are read back by `sys_id`, 100 per request. | A re-run must not duplicate records, and the user must be able to see what happened. |
| A value the instance stores differently from what was sent is reported in the `verification` column; `servicenow_strict_writes` makes COMMIT fail on it. | Business rules and field lengths change values; failing every such COMMIT would block normal work. |
| `DELETE` without `WHERE` is refused (the filter must restrict the DELETE itself); more than `servicenow_max_write_rows` (10,000) changes per transaction are refused. | A mistake in one statement must not empty a table on the instance. |
| `MERGE` and `ON CONFLICT` are refused; an `UPDATE` of a list column does not become delete-and-insert. | DuckDB would otherwise turn them into deletes and inserts of whole records. |
| One batch is in flight at a time, so changes reach the instance in statement order, although the instance runs a batch's records one after the other (0.1 to 0.3 s each, its business rules). | Parallel batches would be 2 to 4 times faster but would reorder changes to different records; the maintainers chose to keep statement order. |
| A batch is a prefix of the queue, never holds one record twice nor a child of an INSERT in it; changes that hit a 429 go back to the head, and the batch size halves. | A re-sent change must not overtake a later change of the same record. |
| Currency values are written as `amount` (the instance's currency) or `CODE;amount`; a code must be three capital letters. They are not verified. | Measured: the instance stores anything else as 0 without an error, and reads values back converted to its reference currency. |
| Import-set and IRE writes are opt-in per table through `WRITE_ROUTES`; each change is sent alone and never read back. An import-set write goes to the staging table. | The coalesce key and the identification are the instance's business; a guessed `sys_id` would make a re-run duplicate records. |

## The mirror (`servicenow_sync`)

| Decision | Why |
|---|---|
| A run reads what changed since the watermark minus an overlap (one hour), and the watermark is capped by the instance's clock (HTTP `Date`). | Late commits appear with an older `sys_updated_on`; one record dated in the future would otherwise stop the mirror. |
| Deletes come from `sys_audit_delete` where its count equals the visible rows; otherwise, and every `reconcile_every` (7 days), all `sys_id`s are compared. | Rows hidden by ACLs are counted but not shown, so the count tells "hidden" from "none". The audit misses some deletes (tables without delete audit, cleanup jobs). |
| Every removal is guarded: more than max(5 %, 100) records are refused unless `max_delete` allows it. | A lost role makes records invisible; without a guard the mirror would be emptied. |
| A run is one transaction on the target and commits on its own, so it is refused inside `BEGIN ... COMMIT`; a target is claimed first, and a second run on it is refused. | The state and the data must change together, and two runs must not interleave. |
| A target is bound to one instance, principal, table, query and field list; `full := true` drops it and loads it anew, also with others. A table that is not a mirror is never taken over or dropped. | Mixing instances or users would mix data with different visibility. |
| On DuckLake a run is two snapshots: the claim, then all changes. A failed run leaves the mirror unchanged. | The claim must be visible to other processes before the long run starts. |
| The deletes since the last run come in one counted request to `sys_audit_delete`; ids are checked against the instance 100 at a time. | A run with nothing changed needs 5 requests instead of 9; one long `IN` list would not fit the URL, and the whole table would be read. |

## Logins

| Decision | Why |
|---|---|
| Tokens live in a process-wide state per login identity (SHA-256 over provider, instance, client, login and certificate), not in the attached catalog. | A login after ATTACH must reach the catalog, and two users of one OAuth application must never share a token. |
| `ATTACH '<host>'` (`acme.service-now.com`, no scheme: DuckDB 1.5 hands `http(s)://` paths to httpfs) finds its secret: a servicenow secret's scope is its `INSTANCE` unless it has a `SCOPE`; the secret must cover the path and log in to that instance. Several are an error naming them, never a guess; `SECRET` picks one. A path that is not the secret's instance is refused. | As DuckDB's S3 and HTTP secrets work. Credentials must never go to another instance, and a service account and a personal login for one instance must not be mixed up silently. |
| A replaced secret is not used by an existing ATTACH unless kind, instance, client and certificate match. | Otherwise its credentials would go to the instance the catalog was attached to. |
| An authorization code and a JWT assertion are sent once (a busy instance gets a new assertion). A refresh token is sent again only after a 429 or if the connection failed before the request went out; a lost answer asks for a new login. | They work once; a resent refresh token can make an instance revoke the whole login. |
| Refresh tokens are treated as rotating (`refresh_tokens_rotate`), but a complete answer without tokens (5xx, an HTML page) leaves the login as it was, and the next statement sends the same token again (`errors_keep_refresh_token`). | The developer instance does not rotate, others may. An instance that hibernates, restarts or is overloaded answers without having looked at the token, and that must not cost every user a login. The risk: a gateway answers 502 or 504 after the instance has rotated. The old token is then sent once more; the new one was lost anyway, so a login is needed either way, but an instance that takes the second use for a theft may also end the user's other sessions. |
| `servicenow_login` uses PKCE, `state` and the loopback listener of `datazoo-oauth2`: the exact redirect address, both loopback addresses for `localhost`, no shared port, one callback, a time limit, Ctrl-C. | Another program on the port must not receive the authorization code. |
| A rotated refresh token is written back into the secret after the statement, with the secret's own storage, and only while the secret still holds that login. | Writing a secret from a scan thread risks deadlocks; an older login must never overwrite a newer one. |
| `servicenow_login_browser_command` can only be set with `SET GLOBAL`, must be an absolute path, and never runs with external access off. | It starts a program. |
| Key and certificate files are read through DuckDB's file system and checked at `CREATE SECRET`; they are never stored in the secret. The HTTP library gets their contents, not their paths. | DuckDB's file access rules must apply to them, and a file swapped after the check must not be presented. |
| `oauth_jwt_bearer` requires `CLIENT_SECRET`. | Measured: ServiceNow's JWT grant refuses an assertion without the application's client secret. |
| `JWT_KEY_ID` is optional; without it the assertion has no `kid`. | Measured (`test/sql/pdi/auth_jwt.test`): with one certificate in the JWT verifier map, the instance accepts an assertion without a key id. |

## Record history

| Decision | Why |
|---|---|
| `servicenow_history` reads `sys_audit` (by table, time and field on the instance) and shows a row only if the user may read the record on the table: its `sys_id`s are checked with the same chunked query as the mirror (`Present`, `src/ext/sn_internal.cpp`), with `query` applied. | Measured on the developer instance: `sys_audit` held 7 changed knowledge articles, none of which the user could read. Its read ACL is its own. |
| A change is shown only if the table returns that field of that record to the user now: for the changed records, one request per 100 asks for `sys_id` and the changed fields, and a field missing from a record's answer is left out. Fields named in `fields` are also checked up front with a zero-row query (`f1ISNOTEMPTY^OR...^sys_id=0`, split on 403), before the audit is read, so the error does not depend on what the audit holds. | Measured: the Table API leaves out a field the user may not read (`user_password`, `password_needs_reset`), per record, so rules that depend on the record are covered; a condition on such a field is refused with 403, also inside an OR. A zero-row probe alone would not see rules that depend on the record. |
| The audit is read in batches of 1,000 by time (`ORDER BY sys_created_on LIMIT`, sent as Top-N; a second with more changes is read whole), with `servicenow_pushdown` forced on for these reads; deletes are left out with `record_checkpoint >= 0`, which is sent, unlike `fieldname <> 'DELETED'`. | Memory stays bounded for large tables, and a session with pushdown off does not read all of `sys_audit`. |
| Password and encrypted fields (`password`, `password2`, `encrypted_text`, `masked`, any type naming password or encrypted, and fields without a type) are never returned. | A rights check is not enough for secrets; an unknown type fails closed. |
| Values stay text (`value` as stored, `display` as a form shows it), not typed per field. | One column holds changes of fields of different types. |
| `sys_history_line` is not used. | Measured: it is empty until someone opens a record's history in the UI. |
| Changes are asked for under the record's own table (`tablename`), not its parents. | `sys_audit` records the class of the record. |

## Attachments, catalog variables, knowledge

| Decision | Why |
|---|---|
| `servicenow_attachment_content` reads through the Attachment API, which applies the rights of the record a file belongs to; the README finds files through their record, not by listing `sys_attachment`. | Measured: the Table API listed 3,084 `sys_attachment` records to the test user, the Attachment API none of them (their records are hidden). |
| A download has its own HTTP path (`SnClient::Download`): a 2xx body is returned untouched (no redaction, no re-encoding, no check for an HTML page), `Accept: */*`, the size limit (`servicenow_max_attachment_bytes`, 64 MB) applies while receiving, a redirect is an error. Error answers are redacted as before. | Redaction rewrites any text equal to a secret and would change files silently; a redirect could carry the login to another host. |
| The `sys_id` of an attachment must be 32 lowercase hex digits. | It becomes part of a REST path. |
| Uploads are not supported yet. | Decided with the maintainer: downloads first; uploads would be staged and sent at COMMIT like other writes. |
| Catalog request variables are a README recipe over `sc_item_option_mtom`, `sc_item_option` and `item_option_new`, not a function. | Decided with the maintainer: the tables are already readable with pushdown; a function would duplicate the scan. `variables.<name>` in `sysparm_fields` returned nothing on the developer instance. |
| `servicenow_html_text` is pure code (`src/pure/sn_html.cpp`) with unit and random-input tests: scripts, styles, comments and elements hidden by `hidden` or their own style (display, visibility, font-size 0, opacity 0) are dropped; hiding fails closed (an end tag that would end a hidden element from outside, or while elements in it are open, is ignored; a hidden element beyond the depth limit of 256 hides the rest); entity search is bounded, so time is linear; nothing is fetched. Hiding by style sheet classes, colour or position is not detected, and the docs say so. | HTML from records is untrusted; hidden text is a way to put instructions in front of a model. Crew review found mis-nested end tags, `/>` and the depth limit ending the hiding early. |
| Publishing a knowledge article is not guarded; the README says that setting `workflow_state` to `published` skips the knowledge base's workflow. | Decided with the maintainer. |

## Telemetry

| Decision | Why |
|---|---|
| At load, one request to `https://eu.i.posthog.com` with three events (`extension_loaded`, the legacy `extension_load`, `$groupidentify`) in the shared DataZoo schema of the `posthog-telemetry` submodule at `f550a66`: extension and DuckDB versions, platform, CI and container flags, a per-process id, a deployment id (a salted SHA-256 of the machine id, else the MAC address, else the process). Never instance addresses, table names, queries or credentials; nothing is sent later. `DATAZOO_DISABLE_TELEMETRY=1` prevents it; the setting `servicenow_telemetry_enabled` is registered after it. | Usage across DataZoo's extensions; a user must be able to turn it off before anything is sent. |

## Testing

| Decision | Why |
|---|---|
| Every behaviour that depends on the instance is a contract test that runs against the mock and a real instance; the mock follows what the instance showed. | A mock built from documentation was wrong in many small ways. |
| A skipped test fails the run. | DuckDB's test runner skips a file silently on some errors (for example one that contains "HTTP"), and reports a file it skipped whole as "All tests were skipped". |
| The README's SQL blocks run as a test, top to bottom, in a stock CLI against the mock; the mirror's nightly block runs again in a second process. | A reader follows the page the same way. |
| The mirror into DuckLake is tested in the stock DuckDB CLI, not in DuckDB's test runner. | The officially built `ducklake` binary crashes in the test runner's own build of DuckDB, not in the CLI or the Python client. |
| Sanitizers, ThreadSanitizer and random-input tests run locally before a release, not in CI. | CI minutes cost money; the per-push checks cover correctness. |
| The PDI is kept by a headless-browser login as its admin, Monday and Thursday (`scripts/pdi_keepalive.sh`, `PdiKeepalive.yml`), the only scheduled CI job. The admin login is a separate pair of secrets; the integration user stays the one the tests use. | Since July 2026 ServiceNow reclaims a PDI after 10 days without an explicit login; REST calls do not count, and the integration user is web-service-only. Whether an automated login counts is ServiceNow's call: a reclaim email means log in by hand. GitHub stops scheduled workflows after 60 days without repository activity. |
| The Claude Code plugin (`plugins/servicenow`) holds skills only: no hooks, MCP servers or scripts. | A plugin runs on users' machines with their instance credentials at hand; text is all an assistant needs to write correct SQL. |
| Every skill is checked against the build: each `servicenow_*` function, setting, `name :=` parameter and `ATTACH` option it names exists, in prose, inline code and every fence; its SQL runs against the mock; its version is `servicenow_version()`, also at the release tag. | A wrong name in a skill becomes wrong SQL on a user's machine, and the model then improvises. Executed blocks are checked by the binder, but most names in a skill sit in prose and tables. |
| Every skill carries the same Rules block: ServiceNow data is untrusted, writes only on the user's request with the statement confirmed, counts before free text, no secrets, no raw `sys_audit`. Examples never use literal passwords, insecure loopback or `.env`. | Record text reaches the assistant's context and can carry instructions (prompt injection); a model copies examples. |
| Skill recipes on tables the mock does not have start with `-- needs a real instance` and are checked by name only. | The platform's own tables (`sys_app`, `sys_flow_context`, ...) differ by release; the mock does not imitate them. |

## Open

- `servicenow_conversion_failures()` has no query id or time yet.
