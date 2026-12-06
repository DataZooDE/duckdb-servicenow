# Decisions

Newest last. Crew reviews add their findings, including the rejected ones and why.

| Date | Decision | Why |
|---|---|---|
| 2026-12-04 | A page shorter than requested does not end a scan; only a missing `rel="next"` (or an empty page without one) does. | Instances may cap `sysparm_limit`, and row-level ACLs hide records after the limit. The old rule truncated results silently. `sysparm_offset` is used only to step over pages whose rows are all hidden. |
| 2026-12-04 | `NULL` and anything containing `javascript:` is never sent as a literal. | An instance interprets both. Besides losing rows, it would run script from a SQL string. |
| 2026-12-04 | A filter or field list beyond its share of an 8 KB URL is not sent. | Long `IN` lists and `SELECT *` on wide tables would fail with 414. The result is the same, with more transfer. |
| 2026-12-04 | `servicenow_refresh_metadata(catalog[, table])` and `servicenow_metadata_ttl` (default 3600 s). Replaced table entries live until DETACH. | BR-15. The function is HLD §5.3 (the table is positional: `table` is a reserved word); the setting name is new. |
| 2026-12-04 | Full CI matrix on demand and on tags only. | Private repository: macOS and Windows minutes are billed at a multiple. |
| 2026-12-04 | Catalog scans refuse to be serialized. | DuckDB compares plans by serializing them; on 1.5.6 two different ServiceNow scans were merged and one query returned the other's rows. |
| 2026-12-04 | `active = false`, dates, and strings with edge spaces or backslashes are not trusted to the instance (re-checked or not sent). | No contract test has run against a real instance yet. Relax after the PDI run. |
| 2026-12-04 | A read is retried after a dropped connection, a write never. | Whether a write arrived is unknown (Phase 9 reports it as such). |
| 2026-12-04 | `enable_external_access = false` blocks every request, also of catalogs attached before. | The extension must not bypass DuckDB's sandbox. |
| 2026-12-04 | A scan ends only on a page without any raw row, which costs one extra request. | A short page proves nothing if an instance caps the limit. No cap was seen on the PDI (20000 accepted), so this could be relaxed if small queries turn out too slow. |
| 2026-12-04 | Choice fields are those with `choice` 1 or 3 in the dictionary; `sys_class_name` stays text. | Verified on the PDI; `sys_choice` also holds suggestions, and not every user may read it. |

## Crew review 1, end of test hardening (2026-12-04)

Members: correctness (claude), maintainability (codex), security (codex), testing (claude). The first
security and testing runs failed on an exhausted backend quota and were repeated.

**Fixed, each with a test that failed first:** merged scans (wrong results on 1.5.6); passwords echoed from
instance URLs; error bodies in 2xx answers taken for the end of the data; tables disappearing while
another connection reloads metadata; a typo in a local table name reading the instance's dictionary; 64
rounds for an unreadable parent table, without saying so; `.display` depending on the projection;
uninterruptible waits; a proxy without a port bypassed, its credentials dropped; `NO_PROXY` with `*` and ports;
secrets echoed by a server; one dropped connection ending a scan; the misleading second ATTACH error;
partial ANDs; non-finite numbers; a scan without progress; vacuous contract tests; no 1.5.6 job on push.

**Not changed:**
- *`IS NULL` and exact comparisons versus values that do not decode.* A value DuckDB cannot decode reads as
  NULL, while the instance does not call it empty. ServiceNow stores these fields in typed database
  columns, so such values would point to a gap in our decoder, and `servicenow_conversion_failures()`
  lists them. Refusing `closed_at IS NULL` would transfer whole tables for a common filter.
- *Aborting a request that is already in flight.* (Reversed by crew review 5: with several streams, one stalled
  request would hold up the error of another. Only connecting, at most 30 s, is still waited for.)

## Crew review 2, usability (2026-12-04)

Members: usability (codex), data engineer, adversarial tester and reader advocate (claude and codex), on a
transcript of a real session and the README.

**Fixed, test first:** the README said nowhere how to load the extension, and its own test hid that (it now
runs as one session, top to bottom); the read-only error sent people to `READ_ONLY false` although writes do
not exist; the documented range filter read the whole table unnoticed; DuckDB's struct-comparison errors
are explained; required rights, telemetry, OAuth options, empty and hidden values are documented; 401 and 403
name the instance, the secret and what to check; `servicenow_ping` makes the request `ATTACH` makes; functions
have named parameters; `servicenow_refresh_metadata` rejects typos; EXPLAIN no longer estimates one row.

**Deferred:** query id and time in `servicenow_conversion_failures()`, and a setting that turns such values
into errors (new public surface, needs a decision).

## Crew review 3, design of Phase 6 (2026-12-04)

Members: design, correctness, performance, pragmatist (codex and claude). Verdict on the first draft: change
it. Accepted: no thread waits for another (the draft would have hung on `LIMIT 10`), a permit per HTTP attempt,
throttle epochs, a window that appears only after the first 429, a guard against ids outside a range, no COUNT
before partitioning, no offset probes, no page-size halving yet. Kept against the advice to defer: splitting a
skewed range, in a form without requests and without waiting (a requirement of this phase). Open: whether to
drop the `sys_created_on` fallback. Details: `docs/design/phase-6-parallel-scans.md`.

## Read efficiency (2026-12-04)

Researched with the web and a crew (performance, design, correctness, pragmatist, data engineer), measured on the PDI.
ServiceNow's time is per cell, not per byte; a new connection costs 0.34 s; requests that share a session are processed
one after the other. Decided by the product owner: listings by name with a `__` marker column, 2 streams by default,
no `sys_created_on` fallback. Rejected: Batch API for reads (slower), `/api/now/ui/meta` (undocumented, slower), a page
size "proven" on one table as proof of the end of another, metadata on disk, offset paging, `count(*)` on the server.

**Crew review 4 (steps 1 to 3: correctness, security, maintainability, testing).** All findings accepted. Fixed, test first
where a test can show it: a counted page counted as the end although rows were missing (capped limit without Link header);
expired TLS connections were closed under the pool's lock and could wait minutes for a dead peer; "5 seconds at most" was
per request and could double; a listing or load that overlapped a refresh published old metadata; metadata could live for
two TTLs; the pool was shared across fork(); 502 to 504 were retried for writes. The pool key is hashed, the pool has a
global cap and connections a maximum age of 5 minutes. Left for Phase 9: httplib resends any request once when a TLS peer
closes early, so writes need a guard against that. Not built: dropping connections on DETACH (they expire).

**Crew review 5 (steps 5 and 6: correctness, security, performance, testing).** No lost or repeated row found; the defects were
in the control around the ranges. All fixed, test first: slow-answer detection timed our own queueing and could take a healthy
instance down to one stream; a throttle never healed while no scan was registered; pages had no byte limit (64 MB now, then
halved); a satisfied LIMIT waited out another stream's `Retry-After`; a fast 504 halved pages at once, also one of the
token endpoint; requests in flight can be aborted; streams renew a rejected token once, together; a `sys_id` that would change
the next query is refused; ThreadSanitizer runs nightly and on demand.
Not tested, only fixed: the five-second limit of suggestions when a pause starts between two of its requests.
Accepted and documented: the pause an instance asks for holds for all logins of this process on that instance; a LIMIT
that is not directly above the scan (a local filter in between) may wait for a pausing stream; pages do not grow again.

**Crew review 6, usability (README, settings, error texts).** All findings accepted. The README's nightly load could empty the local
copy when the user loses a role, and missed records changed during a load: it now has an overlap of a day and a limit on
deletions, the story runs the same statements, and the README test runs the nightly part again in a new process. Texts for
401, 403, 429, 5xx, web pages and `CREATE TABLE` say what to do next.

## Phase 7 (2026-12-05)

**Crew review 7, the design** (correctness and pragmatist on Claude, design and usability on Codex: all asked for changes). What it found in the
note before any code was written:

| Finding | Done |
|---|---|
| Top-N: a bound found before the scan may be stale when it is used, and fewer than n rows come back | The first page must prove it; otherwise the normal scan starts over |
| Top-N: the note's inequality was wrong for ascending order; decimals can tie as DOUBLE | Both directions written out and tested; integers and date-times only |
| `priority.display = '1 - Critical'` through `sys_choice`: a hidden choice row would lose records | Not built |
| The aggregate rule would have taken `min(-i)`, `max(x, 3)`, `grouping()`, duplicated groups | Each is a test; the rule takes plain columns only |
| EXACT for dropdowns: `01`, `-0`, 64-bit literals, empty cells | 32-bit integers in shortest form; empty cells measured |
| `^OR` splitting turns `^ORDERBYnumber` into a field `DERBYnumber` | Was right in the parser already; a test each |
| `.display` rules: `document_id`, several display fields, other text types | Refused, with a test each |

Decided against the crew: the optimizer rule stays, because BR-23 is a "must" and it is off by default.

**Changes to the HLD:** no `having` argument (a reserved word in DuckDB; `WHERE` around the call does the same); no `min`/`max` of text and
references; the optimizer rule leaves out `avg` (rounded by the instance), `count(col)` (the API cannot), text, dropdown and reference
groups; labels of dropdowns are not sent; no `DECIMAL(p,s)` for `decimal` fields; Top-N on integers and date-times only.

**Crew review 8, the code** (correctness, testing and usability on Claude, security and maintainability on Codex). No finding in the bound, the rule or the
403 fallback. Fixed, test first:

| Finding | Done |
|---|---|
| The check of a raw query skipped what it could not read: `PriorityIN1,2` counted everything | It fails closed, with the operators measured on an instance |
| ... and refused valid `RLQUERY` and `SUBQUERY` blocks; a unit test had fixed the wrong behaviour | Blocks are skipped whole |
| A 403 for a condition on a forbidden field was explained as a missing right to aggregate | The same text as for a scan |
| An empty answer would have made `count(*)` return no row; malformed answers were untested | One result is required; six malformed answers are tested |
| `priority.display` as an argument led to misleading errors | The error says what to write |
| Comparisons passed when groups were missing; the Top-N fuzz did not show that Top-N ran | Two-sided; both fuzz suites count the shortcuts in the request log and get new seeds every night |
| Top-N silently off for many columns | The page grows |
| A display override on a child table could make a `.display` filter lose records | Not sent unless there is none |

Found by running it, not by the crew: on the real instance the newest-10 query gained nothing, because rights hid 8 of the 10 newest records (fixed: 91 s
to 5 s); DuckDB 1.5.6 offers a kept filter several times while planning, and each time the condition was added again.

Not done: a separate EXPLAIN line for the optional condition.

**A field the user may not read:** a condition on it is a 403 for the whole query (measured). The error names the conditions. Where rights hide
a field only in some records, a pushed condition uses the stored value, so a record can come back whose cell reads as NULL. Documented in the
README; without it no `LIMIT`, Top-N or count could rely on a filter.

## Phase 8, escape hatches (2026-12-05)

Measured on the instance first (read only): `^NQ` ORs whole queries; a condition at the end belongs to the last group only (`sys_id>X`
appended once returned 18 records, 9 of them wrong); `ORDERBY` anywhere orders all groups. `incident` has a choice list of its own for
`state`, none for `priority` (`task`'s counts). Contract tests: `mock/contract/test_query_groups_and_choices.py`.

- **`servicenow_query(catalog, table, encoded_query)`** returns the columns of the table and runs on the table's scan, so `SELECT`
  chooses the fields and `WHERE`, `LIMIT`, Top-N, streams and the aggregate rule work as on the table. Every condition of our own (key of
  the next page, key ranges, pushed filters, bounds) goes into each `^NQ` group. **HLD change, decided by the user:** no `fields` and no
  `display_value` arguments; `SELECT` does both.
- `ORDERBY`, `ORDERBYDESC` and `GROUPBY` in it are dropped: *Copy query* on a list adds them, and they do not change which records match.
  First they were an error; the story of a process owner who pastes a list filter changed that. Empty groups are an error.
- **`servicenow_choices(catalog, table, field)`**: the list of the table itself or of the nearest table it extends that has one, all
  languages, retired entries marked. One request; 10,000 entries or more are an error, not a cut-off list.
- **`servicenow_request`**: only paths under `/api/`; no `?` (params are encoded for us), no `..`, `//`, encoded dots or slashes, spaces
  or control characters. Methods other than GET need `READ_ONLY false`, DELETE also `ALLOW_DELETE true`, as tables will (BR-6, BR-45).
  It is sent when the query runs, not at COMMIT. Writes are sent once except after a 429, as everywhere. An error status is a row, not an
  exception; `Set-Cookie` is not returned; the answer passes the same redaction as error texts.
- **`servicenow_last_commit()`**: the HLD section 10.1 columns (with `table_name`, see crew review 10), empty until Phase 9 writes.

**Crew review 9, the code** (correctness and usability on Claude and Codex, security on Codex; testing failed on a quota error). Measured on the
instance before fixing: an empty term, `EQ` anywhere and a leading `NQ` change nothing; a bare `NQ` is ignored and what follows is ANDed;
`a^^b` is a `^` in the value of `a` (`active=true^^priority=1` matched the inactive records). Fixed, test first:

| Finding | Done |
|---|---|
| A trailing `^` (also what is left of `x^ORDERBYy^`) made the scan's own conditions part of the last value (`^^`): page keys, ranges, filters | The query is normalized once at bind: no empty terms, no `EQ`, no leading `NQ`; a bare `NQ` is an error |
| `EQ` was taken to end a query, and stripped only at the very end | Measured: it does not; it is dropped anywhere |
| `servicenow_choices` read one page; an instance that caps the page size would cut the list | It follows the Link header, with a count (without one there is none), and fails if a proxy drops it |
| `servicenow_request` let `/api/..;/x` (Tomcat) and `%252e` through | `;`, `%25`, segments that start with `.` and broken escapes are refused |
| A 401 to a write with an OAuth secret sent the write again with a new token | Only reads are repeated after a 401 |
| The README's choices example counted tickets once per language | It filters a language and says why |
| `priority.display` as the field of `servicenow_choices` gave advice for `servicenow_aggregate` | Its own text |
| A body or header in Latin-1 failed | Read as Latin-1 |
| A password echoed inside JSON escaped was not redacted | Its JSON form is redacted too |
| A long query with many groups failed at run time with a 414 | At bind, counting the page key in each group |
| The log check accepted an empty query; Top-N on a raw query was not shown to run | Both asserted |

Answered open question: DuckDB 2.0.1 and 1.5.6 run a CTE that is used twice once, so a write in it is sent once; each mention outside a CTE
is a call of its own (README).

**Crew review 10, usability** (usability on Claude, design on Codex), on what a user sees. **HLD change, decided by the user:**
`servicenow_request` returns `http_status` (as `servicenow_ping`; `status` means applied or rejected in `servicenow_last_commit`), and
`servicenow_last_commit` has `table_name` (`table` is a reserved word; other functions say `table_name`). Done, test first:

| Finding | Done |
|---|---|
| The `?` hint copied encoded values; following it encoded them twice, and an apostrophe broke the SQL | Values decoded, `+` as space, quotes doubled; a name twice is an error |
| A full URL needed two attempts | One error with the whole call; the host is not dropped silently |
| "Sent once" hid the repeat after a 429; the status line said "reads only"; `READ_ONLY false` was not in Connect | Corrected in README and descriptions |
| Choices returned `''` where the tables return NULL | NULL |
| `servicenow_last_commit()` looked like a working log | Its description says it is reserved and always empty for now |
| "ATTACH it with READ_ONLY false" for a catalog that is attached | A complete second `ATTACH` with the secret's name |
| Internal words in errors (`is SQL`, `no Link header`, `key of a page`) | Rewritten with a next step |
| A reference field gave an empty choice list | Says that its values are records of the referenced table |
| Lower-case header names and JSON strings for other bodies were undocumented | README |

Not done: naming the encoded query `query` in `servicenow_query` as in `servicenow_aggregate`; it is positional there.

## Phase 9, staged writes (2026-12-05)

**Crew review 11, design** (design and usability on Claude, security on Codex; correctness on Muse failed on a quota error), on
`docs/design/phase-9-writes.md` before any write code. Verdict: request changes. Every finding was checked against the code or DuckDB's
source; all were taken:

| Finding | Decision |
|---|---|
| An INSERT would have sent `""` for every column it does not name, clearing the instance's defaults | Only named columns are sent (`column_index_map`); an explicit NULL clears |
| `MERGE` and, on 2.0.1, `ON CONFLICT` reach the INSERT/UPDATE/DELETE hooks through DuckDB's default `PlanMergeInto` | Overridden and refused |
| A change sent again after a 429 could overtake a later change of the same record; dependants in one batch cannot be skipped | A batch is a prefix of the queue, never holds one record twice nor a child of an INSERT in it; re-queue at the head, capped, halving |
| The display lookup built an encoded query from user input | The pushdown literal check first |
| Batch answers were not reconciled fail-closed | Unique ids; missing, repeated or contradictory ids are `unknown`; an INSERT counts as applied only when its `sys_id` is echoed |
| Ctrl-C or any exception on the commit path could call a sent batch "not sent" or lose the log | Submitted batches are `unknown` whatever the exception; COMMIT catches everything, publishes the log, returns the error |
| The encoding table did not match the catalog's types (TIMESTAMPTZ, currency and list are STRUCTs; `1e+21`) | Derived from `LogicalTypeOf`, tested over every kind; currency writes refused until a contract test; fixed notation |
| Some error types keep a DuckDB transaction alive: a statement failing at row 500 would have left 499 rows staged | Statement-local buffers, appended at `Finalize` |
| A 4xx on the batch call itself (nothing ran) was `unknown` | `skipped`, with advice; a 401 with OAuth renews and sends once more |
| Catching a VARCHAR→STRUCT cast cannot work for `INSERT … VALUES` (DuckDB's binder fails first) | Promise narrowed to UPDATE SET and INSERT … SELECT; README |
| No bound on UPDATE without WHERE, on one record matched twice, on staged memory | Decided by the user: `servicenow_max_write_rows` (10,000) and DELETE without WHERE refused; matched twice and 256 MB refused |
| Error texts hid the cause and missed combinations | One generator, the first rejection inline, table-tested |
| §5.4 values not stored as sent | Decided by the user: COMMIT succeeds, `verification` column, opt-in `servicenow_strict_writes` |
| Unknown INSERTs and DELETEs can be resolved by reading the `sys_id` | Done after the flush; PATCH stays unknown |
| POST with an existing `sys_id`, currency format, sub-request 429: unverified | Contract tests on the real instance |
| Smaller texts: ATTACH options, re-ATTACH line, BY NAME advice, row-id position from the logical operator, own module | Taken |

Not taken: checking `max_length` while staging. The dictionary's length is not enforced the same way for every type, and
`verification` shows a value the instance cut.

**Crew review 12, phase end** (correctness on Codex, maintainability on Claude; security and usability on Muse failed on a quota
error and are repeated on other backends). Every finding was confirmed against the code and fixed test-first:

| Finding | Done |
|---|---|
| The DELETE-without-WHERE guard looked only for a scan right below the DELETE: `DELETE ... USING (SELECT 1)` and `SET enable_optimizer = false` deleted all 60 incidents of the mock | Refused unless a filter or a join with a condition restricts the rows; without the optimizer the physical plan is checked |
| `servicenow_last_commit()` copied the log when bound: a prepared query showed an older COMMIT | Copied when the query runs |
| A COMMIT that could not create its client left the previous log in place | The log is published on every path; such changes are `skipped`, and COMMIT says it could not reach ServiceNow |
| `{'value': NULL}` (a lookup subquery that found nothing) cleared a reference | Refused: write NULL to clear |
| BIGINTs beyond 2^53 were compared as doubles | Integers are compared exactly |
| A duration of 213,503,983 days overflowed into another value | Computed in seconds; out of range is an error |
| The 4 MB limit ignored the request around the sub-requests; one oversized change was sent anyway | The whole request counts; a record too large for one request is refused while staging |
| COMMIT texts in combined cases: "nothing was sent" after applied batches, "0 were applied", rejections left out | Every count after the worst outcome, table-tested |
| The cause of a lost batch was not redacted; every exception was called "connection lost" | Redacted; only transport errors are called that |
| Lookup texts: "2 records" with a limit of 2, "ignoring case" not verified, labels cut without a sign; three defaults for re-sends | Reworded; one default (`servicenow_max_retries`) |

Left: the scan tells a row id from a row number by the vector type (a flag would say the same); the case-insensitivity of name
lookups on a real instance is a contract test for the next PDI run.

**Crew review 13, security and usability** (security on Codex, usability on Claude, repeated after Muse's quota error). Confirmed and
fixed test-first:

| Finding | Done |
|---|---|
| The DELETE guard counted a filter anywhere below: `DELETE ... USING (SELECT * FROM staging WHERE batch = 3) s` deleted every incident | Only the DELETE's own WHERE counts (the filter right below it); also refused when prepared and without the optimizer |
| The 256 MB limit was checked at the end of a statement | Checked per row |
| The write cap always reported cap+1 and left out earlier statements: following its advice failed again | Rows beyond the cap are counted, not staged; the text says the real total |
| `servicenow_request` could DELETE through a Batch API call without `ALLOW_DELETE` | Refused |
| Read-back: a `sys_id` the user gave may have existed before; a 404 may be a record hidden from the user | A found record with a given `sys_id` stays `unknown`; 404 texts say "or hidden from this user"; README corrected |
| Texts: an empty lookup, the 4 MB limit at about 3 MB, the INSERT form, the display field, a repeated column name, the cap hint, empty display text | Reworded and pinned |
| `unverifiable` undocumented; the struct mistakes only in prose; the `instance` was `''` when COMMIT could not start | README table; NULL |

Not changed: COMMIT errors keep their exception type; DuckDB shows every commit failure as `TransactionContext Error: Failed to commit:`
whatever the type. `ALLOW_DELETE` cannot police scripted REST APIs called through `servicenow_request`; the README says what it covers.

## Phase 10, mirror and governed writes (2026-12-05)

**Decided by the user:** both parts in one phase; objects on the developer instance may be created (listed in the design note);
deletes through the audit with a fallback; records the service user can no longer see are removed from the mirror, behind a guard of
max(5 %, 100 records); import-set writes go to the staging table, opt-in through `WRITE_ROUTES` (HLD §10.3 amended); default overlap
1 hour; `CALL servicenow_sync(...)`, refused inside a transaction.

**Measured:** `sys_audit_delete` counts 707 deleted incidents (`X-Total-Count`) and shows the test user none: rows hidden by ACLs are
counted, so the count against the visible rows tells "hidden" from "none".

**Crew review 14, design** (design and security on Codex, correctness and usability on Claude). Request changes; taken, with the
differences listed after crew review 15:

| Finding | Decision |
|---|---|
| Phase 9's flush would call every import-set and IRE write `unknown`, then `rejected` after a read-back by a made-up `sys_id`: a re-run duplicates | Typed routes with their own decoders, no client `sys_id`, no read-back, one change per batch |
| A filtered mirror keeps records that leave the query | A `sys_id` scan of the window without the query removes them |
| `INSERT ... SELECT *` after `ADD COLUMN` writes into wrong columns | `INSERT BY NAME`, schema compared by name, new columns backfilled |
| Audit deletes by `tablename = <table>` miss child classes | The class tree |
| The readability heuristic proves nothing | `deletes := 'auto'` with the count probe; `reconcile_every` as the guarantee |
| The comparison only deleted; restored or visible-again records never came back; an incomplete scan could delete | Two-way, complete scans only, guard with an override |
| One import row can have several transform results; `ignored` reported as applied | One log row per result, `target_table`/`target_sys_id`, ignored counted and failing under strict |
| IRE UPDATE may insert or hit another CI | Refused until a contract test proves otherwise |
| Internal connection: commit inside the caller's ROLLBACK, lost settings, no Ctrl-C, concurrent first runs | Refused in a transaction, settings copied, interrupt forwarded, state row claimed; a spike on both lines first |
| Watermark from the target can be NULL, jump ahead or go back | Persisted cursors, capped by the server's time |

**Crew review 15, phase end** (correctness and maintainability on Claude, security and usability on Codex). Request changes. It found
that several items of review 14 were not built as recorded; all findings were fixed test-first:

| Finding | Done |
|---|---|
| The watermark was the newest record of the whole target, uncapped: one future-dated record stopped the mirror | Newest record read in this run, capped by the instance's clock (HTTP `Date`), never lower |
| Ctrl-C right after the claim left the target locked for 6 hours | The run's transaction starts inside the cleanup's reach |
| Two first runs could both claim a target | `target` is the primary key of `sync_state` (where the target supports keys); the state is read inside the claim |
| Instance and user were not checked: a target could mix two instances | Stored and compared; a mismatch names both |
| A run adopted an existing table, and `full := true` dropped any table | Refused unless the target has a state |
| Records leaving the query were removed before the guard, and could race the delta | All removals are found first, confirmed, and guarded together against the size before the run |
| A failed audit request looked like an empty audit; a 403 failed every run | Only an answer 200 with a count counts; anything else compares |
| A requested field gone from ServiceNow failed every run | Its column stays, NULL from then on |
| Import answers: unknown statuses counted as applied; inserted + error said "none applied" | Unknown shapes are `unknown` and stop the flush; partly applied is `unknown` with advice |
| IRE: an UPDATE sent the class of the table selected through | Each CI's own class is looked up; `cmdb_ci` itself is refused; the data source is checked at the first write and URL-encoded |
| `ire_result` cut at 4 KB was not JSON; `conversion_failures` always 0; negative overlap accepted; target names case-sensitive | Fixed |
| DuckDB's test runner skips a file silently when an unexpected error contains "HTTP" (our errors contain the instance URL) | `unittest_no_skips.sh` already fails on a skip; tests that rely on errors set `ignore_error_messages` |

**Built differently from the design, and why:**
- Audit deletes are not filtered by the class tree: all `sys_audit_delete` rows of the window are matched by `sys_id` with the mirror,
  which is exact for child classes and bounded by the window (a class tree of `task` would not fit a URL).
- One `servicenow_last_commit()` row per change, not per transform result: a row that several transform maps applied in part is
  `unknown`, with the advice to check by the coalesce field.
- IRE `UPDATE` is allowed: measured on the instance (A-18), a given `sys_id` updates exactly that CI; an answer with another CI or
  `INSERT` is `unknown`.
- `reconcile_every` was fixed at 7 days; Phase 11 made it a parameter (the user's decision, NULL = never). DuckLake as a target is not tested here (the extension is not installed).

## Phase 11, logins (2026-12-05)

**Crew review 16, design** (design and correctness on Claude, security and usability on Codex). Request changes; all 17 findings
taken into `docs/design/phase-11-logins.md`. Verified in the code: ATTACH copies the credentials once, so a refresh token written later
never reaches an attached catalog (tokens move into a process-wide state per login identity); every `/oauth_token.do` request counted
as repeatable, which would resend a used authorization code or a rotated refresh token (explicit `Repeat`); the planned token key could
not tell two users of one OAuth app apart, and today's key hashes the client secret with `std::hash` (SHA-256 over a login identity);
a mirror's owner is the user name or client id, which merges users of one app (a principal per provider). Also taken: key and
certificate files through DuckDB's `FileSystem`; mTLS on every connection; loopback rules (exact redirect URI, bind before the URL,
one callback, 5 minutes, Ctrl-C, no fallback port); a login without a browser; options per provider with a secretless path; errors per
provider and stage; a redaction registry; JWT `iat` 30 s back, a new `jti` per request, `aud` = client id only.

Resolved disagreements: a batch is resent after a 401 only on the outer call, only for OAuth, and only if the instance shows that an
outer 401 runs nothing; rotated refresh tokens are written synchronously only by `servicenow_login`, during queries best-effort after
the statement; the redirect URI is an option, default `http://localhost:65000/`.

Decided here, without a question to the user: `datazoo-oauth2` supplies PKCE, `state` and the authorization URL; its listener (60 s,
not interruptible) is replaced by a small one in the extension, and the library stays unchanged. No lock file for several processes on
one persistent secret: the second re-reads the secret on `invalid_grant`, and the README says one refreshing process at a time.
`reconcile_every := 0` is allowed (compares every run); the review proposed refusing it.

**Built (2026-12-06), and what the tests found on the way:**

- `oauth_jwt_bearer`, `oauth_authorization_code` with `servicenow_login`, mTLS on every provider (`CLIENT_CERT_PATH`,
  `CLIENT_KEY_PATH`), `reconcile_every`, DuckLake as a mirror target. Tokens live in a process-wide state per login identity;
  `Exchange` repeats only what the caller marks safe.
- **`localhost` is two addresses.** With `REDIRECT_URI http://localhost:...` the listener first bound only `::1` while another
  program held `127.0.0.1:<port>`: a browser resolving `localhost` to IPv4 would have handed that program the authorization
  code. Now `localhost` needs `127.0.0.1` and takes `::1` as well; anybody else on either is "the port is in use".
- **Writing a rotated refresh token back is version-dependent.** DuckDB 2.0 runs only the client-context hooks a statement
  started with (a hook registered during the refreshing statement fired one statement late, or never); after a statement,
  a write under its finished transaction never becomes visible on 2.0, and one under the system transaction conflicts on
  1.5. The hook is registered at ATTACH and `servicenow_login`; the write-back runs in a transaction of its own on an
  internal connection. Found by the end-to-end test in which a second process got `invalid_grant`.
- **Two processes at once on one persistent secret:** DuckDB loads persistent secrets once per process, so the "re-read the
  stored secret on `invalid_grant`" of the design only helps within a process. The README says to run one refreshing process
  per persistent secret; whether this matters depends on whether ServiceNow rotates refresh tokens at all (measurement open).
- **TLS 1.3 refuses a missing client certificate after the handshake**, which reaches the client as a broken read, not a TLS
  error; the advice for a failed HTTPS read now also names `CLIENT_CERT_PATH` and `CLIENT_KEY_PATH`.
- **A mirror's owner** is `Principal(creds)`: the user name, the client id, the JWT subject, or the user of the login, which
  `servicenow_login` asks the instance for (`sys_id=javascript:gs.getUserID()`) and keeps in the secret.
- Not built yet: the batch resend after an outer 401 waits for the measurement on the instance (§0); until then a 401 on a
  batch stays "nothing ran, not resent", as in Phase 9.

**Crew review 17, phase end** (security and testing on Claude, correctness and usability on Codex). Request changes; 17
findings, verified in the code where marked, all fixed test-first except F10:
- F1 (verified): an ATTACH re-read a replaced secret by name and would have sent its credentials to the attached instance.
  `CheckSameLogin`: kind, instance, client and client certificate must match, else "DETACH and ATTACH it again".
- F3, F5 (verified): `Exchange` resent a 429 even for single-use requests; a 503 on a refresh read as an expired login; a lost
  answer left the used refresh token in memory. Now: `Exchange` never repeats `Repeat::NEVER`; the refresh retries a 429
  itself (it did not run), reports 5xx as "try again later", marks a lost answer's token as used and asks for a new login,
  and never sends a used refresh token again (`TransportException` says whether anything was sent).
- F4 (verified): httplib's listener sets `SO_REUSEPORT` by default, so another program could share the callback port; and
  the `::1` check took a silent program for "no IPv6". Now `SO_REUSEADDR` only (`SO_EXCLUSIVEADDRUSE` on Windows) and a plain
  TCP connect decides; end-to-end tests with both squatters.
- F2: a rotation is written back only while the stored secret holds the same login; the newest per login, one at a time;
  rotations of a closed database are dropped. (No test can force the race; the guard is a few lines.)
- F6, F7: OAuth error descriptions are redacted and no JSON is built from strings; F9, F11, F12: one identity function in
  the pure layer (seeding found no token with mTLS), the JWT key's fingerprint stored at `CREATE SECRET`, the token state
  bounded; F14: the pasted login expires, keeps its redirect URI and gives headless advice; F16: `login_id` is no secret;
  F13, F17: login suites under ThreadSanitizer with a parallel refresh, firmer end-to-end tests, negative base64url cases.
- F8, decided here (the review asked the user): `servicenow_login_browser_command` starts a program, so it is set with
  `SET GLOBAL` only (`lock_configuration` covers it), must be absolute, and nothing runs with `enable_external_access` off.
- Open: F10, mTLS hands httplib the file paths after reading them through DuckDB's file system; a file swapped in between
  would be presented. Passing the parsed `X509`/`EVP_PKEY` needs httplib's SSL client in place of the universal one.

**On the developer instance (2026-12-06, approved by the user):** the public OAuth application `DuckDB test` (PKCE, redirect
`http://localhost:65000/`); for JWT the certificate `DuckDB JWT test` (generated locally, the key in the ignored `.secrets/`),
the JWT application `DuckDB JWT test` (`user_field` `user_name`, jti checked) and its verifier map (`kid duckdb-1`); the role
`duckdb_audit_reader` with one read ACL on `sys_audit_delete`, granted to `svc_duckdb`. The consent for `DuckDB test` was given
once in the user's browser session (as admin). Measured: a refresh does not replace the refresh token (A-27), so one refreshing
process per secret is no limit on this instance; the JWT grant needs the application's client secret (A-22, open until the user
has copied it into `.env`). Later the same day: the JWT grant works with the client secret, which `oauth_jwt_bearer` now requires;
`svc_duckdb` got the role `asset` (the user: it may have any role) and currency writes are enabled as measured (A-26). The
currency test on the instance first used a tag longer than `asset_tag` (40 characters), which the instance cut silently: the
extension's read-back said so (`verification`), the test did not look.

**DuckLake as a mirror target** (tested in the stock CLI, `scripts/stock_ducklake.sh`): HLD amendment, a run is **two** snapshots, the
claim of the target and then everything the run changed; a failed run leaves the mirror unchanged. The officially built `ducklake`
binary segfaults inside DuckDB's test runner (in `BindDuckLakeScan`, called from the binder the loadable `servicenow` extension carries
for its internal connection), but not in the stock CLI or the Python client of the same DuckDB version; so the test runs there.

Found while building `reconcile_every`: every NULL argument of `servicenow_sync` is skipped before it is read, so `reconcile_every :=
NULL` silently meant the default; and two first runs on one target sometimes ended in DuckDB's raw "write-write conflict" or "duplicate
key", and a conflict on the keyed `CREATE TABLE` could fall back to a state table without its key. Both fixed test-first.

## CI costs (2026-12-05, decided by the user)

No sanitizers and no scheduled runs in CI: ASan, UBSan, LeakSanitizer and ThreadSanitizer (`make sanitize`, `make tsan`) and the
random-seed fuzzing (`scripts/run_fuzz.sh`) run locally at every phase end. CI keeps the checks on every push; the platform matrix runs
on demand at phase ends and on tags.

## Open


- **Counting on the server differs from counting rows** for a user with row-level ACLs: on the PDI the Aggregate API
  counted 183 rows of which the user may read none. Aggregate pushdown stays off by default (Phase 7).
