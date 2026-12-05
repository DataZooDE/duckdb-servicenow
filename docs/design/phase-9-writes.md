# Phase 9: staged writes on the Table route

Status: implemented; revised after the design review (docs/decisions.md, crew review 11) and the phase-end review (crew review 12) and two decisions by the user (2026-12-05: a
`verification` column with an opt-in strict mode; a row cap for all writes and no DELETE without WHERE). HLD §10 is the base;
where this note differs, the reason is given, and the HLD is amended at phase end.

## What a user can do

```sql
ATTACH '' AS snw (TYPE servicenow, SECRET sn, READ_ONLY false);              -- writable; deletes still refused
INSERT INTO snw.incident (short_description, caller_id, urgency)
  VALUES ('Printer on floor 3 jams', {'display': 'Abel Tuter'}, {'value': '2'});
UPDATE snw.incident SET assigned_to = {'value': '46d44a…'}, work_notes = 'taken over' WHERE number = 'INC0010042';
BEGIN; UPDATE …; INSERT …; COMMIT;                                         -- sent at COMMIT, in statement order
SELECT * FROM servicenow_last_commit();                                    -- one row per change
ATTACH '' AS snd (TYPE servicenow, SECRET sn, READ_ONLY false, ALLOW_DELETE true);
DELETE FROM snd.incident WHERE correlation_id = 'import-2026-12';
```

Nothing goes to ServiceNow before COMMIT (autocommit: the end of the statement). ROLLBACK, a failed statement, and a closed connection
send nothing of what they staged. SELECTs in the same transaction read the instance and do not see staged changes (BR-43).

## 1. Row identity (spike S-1, done)

`SnTable` declares the virtual column `rowid`, type **VARCHAR**, under `COLUMN_IDENTIFIER_ROW_ID`, and lists it as the row-id column.
The scan emits the record's `sys_id` for it (it always asks for `sys_id`). Table functions keep no row id. The sinks take the row-id
position from the logical operator: the last projection column for UPDATE, `op.expressions[0]` for DELETE. The scan function does not
declare late materialization, so DuckDB never asks it for rows by row id.

## 2. Staging

- `SnTransaction` (one per attached catalog and DuckDB transaction) owns the staged changes and a flag "a DML statement ran on this
  catalog" (set also when it matched no rows).
- Sinks `SERVICENOW_INSERT`, `SERVICENOW_UPDATE`, `SERVICENOW_DELETE` (not parallel) stage into a **statement-local buffer** and append it
  to the transaction in `Finalize`. A statement that fails at row 500 leaves nothing behind, also for error types that do not invalidate
  a DuckDB transaction (binder and some others: `ErrorInvalidatesTransaction`). They return the row count like DuckDB's own DML.
- A change: `{table, op, sys_id, fields (name → encoded text, in column order), field kinds}`. INSERT and UPDATE hold **only the
  columns the statement names**: INSERT uses `column_index_map` and leaves out every column not listed, so the instance's defaults and
  business rules apply (an explicit `NULL` is sent as `""`, which clears); UPDATE holds the SET columns.
- **Refused when the statement is planned**, before a row is read:
  - a read-only ATTACH: "'sn' is attached read-only. To change records, attach the instance once more for writing: ATTACH '' AS
    sn_write (TYPE servicenow, SECRET <secret>, READ_ONLY false)" (as `servicenow_request` says it);
  - DELETE without `ALLOW_DELETE true` (same pattern); DELETE **without WHERE** (checked before DuckDB's optimizer folds `WHERE true`
    away: "DELETE without WHERE would remove every incident record you can see; write WHERE true if you mean that");
  - a table whose `WRITE_ROUTES` route is `import_set` or `ire`: "not implemented in this release"; an unknown route is an ATTACH error;
  - read-only columns (dictionary `read_only`, and `sys_created_*`, `sys_updated_*`, `sys_mod_count`, `sys_class_name`), except `sys_id`
    on INSERT. INSERT without a column list targets every column and fails on the first read-only one, with the advice
    `INSERT INTO sn.incident BY NAME SELECT …` or a column list;
  - `UPDATE … SET sys_id`; `RETURNING` (the outcome is known only after COMMIT; the README shows how to read records back by
    `sys_id`); `MERGE INTO` and `INSERT … ON CONFLICT` (`PlanMergeInto` is overridden: by default DuckDB would route MERGE into our
    INSERT, UPDATE and DELETE sinks; on 1.5.6 ON CONFLICT reaches `PlanInsert` with an `action_type`);
  - a reference or choice column set from a plain VARCHAR where the cast reaches the planner (UPDATE SET, INSERT … SELECT):
    "caller_id is a reference: write {'value': '<sys_id>'} or {'display': 'Abel Tuter'}". `INSERT … VALUES ('46d4…')` fails earlier in
    DuckDB's binder with its own cast error; the README shows the struct syntax next to it.
- **Refused while staging:** values that cannot be encoded (§3); an INSERT `sys_id` that is not 32 lowercase hex digits; an UPDATE that
  matches the same record twice (`UPDATE … FROM`): "UPDATE would change incident <sys_id> twice; make the join match one row per record";
  more than `servicenow_max_write_rows` (default 10,000) changes per transaction, or more than `servicenow_max_delete_rows` (1,000) deletes,
  each with the SET that raises it; more than 256 MB of staged text.

## 3. Encoding (pure, `sn_encode`; table derived from `LogicalTypeOf`)

| Kind | Column type | Sent (`sysparm_input_display_value=false`) |
|---|---|---|
| text, journal, GUID, … | VARCHAR | as is (`work_notes = 'x'` adds a journal entry, A-19) |
| integer, longint | INTEGER, BIGINT | decimal digits |
| decimal, float | DOUBLE | shortest text that reads back as the same double, **fixed notation** (no `1e+21`); NaN/∞ refused |
| boolean | BOOLEAN | `true` / `false` |
| date-time | TIMESTAMPTZ | UTC `YYYY-MM-DD HH:MM:SS`; fractions cut off. A TIMESTAMP literal is converted by DuckDB with the session `TimeZone` |
| date / time | DATE / TIME | `YYYY-MM-DD` / `HH:MM:SS` |
| duration | INTERVAL | `1970-01-01 00:00:00` plus the interval; months and negative intervals refused |
| currency | STRUCT(amount, currency) | **refused in this release** (only NULL): whether the Table API takes `USD;12.50` or the bare amount, and in which currency, is a contract test on the real instance first |
| reference, choice | STRUCT(value, display, link) | `value` if set; else `display`, resolved first (§4); `link` ignored |
| list | STRUCT(value LIST, display LIST, link LIST) | `value` elements joined by commas (an element with a comma refused); a display-only list refused |
| any | NULL | `""` (clears the field) |

A Catch2 test runs `sn_encode` over every `SnKind` and its `LogicalTypeOf`, so the table cannot drift from the catalog's types again.

## 4. Reference and choice by display: resolved by the extension, while staging

**Differs from HLD §10.3**, which sends such rows with `sysparm_input_display_value=true`. That flag applies to every field of the
request (a date-time would be read in the user's time zone and format), and for a name that several records share the instance picks
one without a word.

- reference `{'display': 'Abel Tuter'}`: a GET on the referenced table, `<display field>=Abel Tuter`, fields `sys_id`, limit 2. The value
  passes the literal check of filter pushdown first (no `^`, `@`, line breaks, `javascript:`, not `NULL`); otherwise: "write
  {'value': '<sys_id>'}". None found → "no sys_user has name 'Abel Tutr' (caller_id looks up sys_user.name)"; two → "2 sys_user records
  have name 'Abel Tuter' …; write {'value': '<sys_id>'}". If the display field is not certain (`ShownField` is empty), refused.
- choice `{'display': 'In Progress'}`: the label in the field's choice list (nearest table, as `servicenow_choices`), active entries,
  any language, case-insensitive; exactly one value, otherwise an error with the labels.
- Lookups are cached per statement. A record staged earlier in the same transaction cannot be found by its name: give its `sys_id`.

## 5. Flush at COMMIT

`CommitTransaction` takes the transaction out of its map under the lock, releases the lock and flushes. It **catches every exception**
(interrupts included), always publishes `servicenow_last_commit()`, and returns `ErrorData`: DuckDB marks a transaction whose commit
failed as rolled back without calling `RollbackTransaction`. DuckDB shows `Failed to commit: <text>`.

Pure `sn_flush` (Catch2) holds the plan and the state of every change; a thin executor in `src/ext` owns the `SnClient`.

### 5.1 Batches

Each change is one sub-request of the Batch API (`POST /api/now/v1/batch`) with a unique id: `POST /api/now/table/<t>` (body with the
`sys_id`), `PATCH /api/now/table/<t>/<sys_id>`, `DELETE /api/now/table/<t>/<sys_id>`, with `sysparm_fields=sys_id,<written fields>`,
`sysparm_exclude_reference_link=true`. A batch is **a prefix of the changes not yet sent**, cut where the next change
- would make it longer than `servicenow_batch_size` (default 50) or 4 MB,
- touches a `sys_id` already in the batch, or
- points to (reference or list value) a `sys_id` that an INSERT in the same batch creates.

So no two changes of one batch depend on each other, and the design does not rely on the order in which the instance runs the
sub-requests of a batch. A change that was not run (sub-request 429, listed in `unserviced_requests`) goes back to the head of the queue;
it is sent again at most `servicenow_max_retries` times, with the batch size halved each time, then it is `skipped`.

INSERT gets a client-generated `sys_id` (CSPRNG) unless the user gave one.

### 5.2 Outcome of each change (fail-closed)

The executor marks each batch *submitted* before sending it. Every submitted change is reconciled exactly once by its id.

| What came back | Status |
|---|---|
| sub-request 2xx whose body echoes the `sys_id` sent (DELETE: 2xx) | `applied` |
| sub-request 4xx except 429 | `rejected` (the instance's message and detail) |
| sub-request 429, or id listed in `unserviced_requests` | not run: queued again (above) |
| sub-request 5xx, a 2xx without the `sys_id` echoed, an id missing, repeated or listed twice, a body that is not Base64/JSON | `unknown` |
| the batch call fails in transport, answers 5xx, or no JSON — whatever exception, Ctrl-C included, once submitted | every change of it `unknown`; the flush stops |
| the batch call answers 4xx (nothing ran) | every change of it `skipped`, with the instance's text and advice; the flush stops. A 401 with OAuth renews the token and sends once more |
| the batch call answers 429 | nothing ran: `SnClient` repeats it after `Retry-After` |
| never sent: the flush stopped, the query was cancelled between batches, or an earlier change of the same `sys_id`, or the INSERT it points to, did not end `applied` | `skipped` |

After the flush, each `unknown` INSERT and DELETE is resolved by one GET of its `sys_id` (repeatable, short deadline): found → `applied`
/ not found → `rejected` for an INSERT; not found → `applied` for a DELETE. The row says that the outcome was read back. PATCH stays
`unknown`. Every change on the commit path, and the `SnClient` text for a write that failed in transport, no longer turns into an
interrupt (`sn_http.cpp` checked the interrupt before reporting a lost write).

### 5.3 What the instance stored (decision 1)

The sub-request answer echoes the written fields. For text, integer, boolean, date, time, date-time, and the `value` of references and
choices, the echo is compared with what was sent. Journal, HTML, translated text, script fields, and lists are `unverifiable`, as is a
field missing from the echo. `servicenow_last_commit().verification` is `matched`, `different` or `unverifiable` (NULL when not applied).
For `different`, `error_message` names the fields ("ServiceNow stored a different value for priority: a business rule, a calculated
field or a field ACL decided"); `error_detail` holds `[{field, sent, stored}]`, redacted and at most 4 KB. COMMIT succeeds, unless
`SET servicenow_strict_writes = true`: then it fails with "ServiceNow stored 3 of 50 changes differently than sent; all 50 stay applied,
do not run them again. See servicenow_last_commit()."

### 5.4 COMMIT errors

One generator in `sn_flush`, table-tested (`test/cpp/test_flush.cpp` holds every text verbatim). The worst outcome comes first, in
its own words; the other counts follow. The HLD texts are kept where the HLD has the case.

- unknown: `The outcome of 5 changes is unknown (connection lost during flush: ...): check the records before retrying. Of the others, 37 were applied and stay applied, 3 were rejected and 5 were skipped (not sent). See servicenow_last_commit().`
- nothing could be sent: `COMMIT could not reach ServiceNow, so nothing was sent: <why>. Of 2 changes, 2 were skipped (not sent). See ...`
- a refused batch call: `ServiceNow refused the batch request, so the changes in it did not run: <instance's text>. Of 3 changes, 1 was applied and stays applied (ServiceNow has no rollback), 1 was rejected and 1 was skipped (not sent). See ...`
- cancelled: `COMMIT was cancelled. Of 3 changes, 1 was applied and stays applied (ServiceNow has no rollback) and 2 were skipped (not sent). See ...`
- rejected (HLD): `ServiceNow rejected 13 of 50 changes; 37 were applied and stay applied (ServiceNow has no rollback). First rejected: update of incident <sys_id>: Operation Failed (<detail>). See servicenow_last_commit().` With nothing applied: `...; none was applied.`
- skipped only: `2 of 5 changes were skipped (not sent); 3 were applied and stay applied (ServiceNow has no rollback). First skipped: ...`
- strict, stored differently: `ServiceNow stored 3 of 50 changes differently than sent; all 50 stay applied, do not run them again. See ...`

## 6. `servicenow_last_commit()`

Connection-local. Replaced by every COMMIT of a transaction that ran a DML statement on a ServiceNow catalog (empty when it changed
nothing), kept otherwise, so reading it does not clear it. Columns: `seq`, `instance`, `table_name`, `op` (`insert|update|delete`),
`route` (`table`), `sys_id`, `status` (`applied|rejected|unknown|skipped`), **`verification`** (new, decision 1), `http_status`,
`error_message`, `error_detail`, `transform_status` (NULL), `ire_result` (NULL). `servicenow_commit_log_table` is not part of this phase.

## 7. One writer per transaction (spike S-2)

DuckDB refuses a second modified database in one transaction for any catalog. Writing ServiceNow and a local table in one transaction
fails with DuckDB's error; the README shows "write to ServiceNow, COMMIT, then store `servicenow_last_commit()` locally".

## 8. Settings

`servicenow_batch_size` (50; 1…100), `servicenow_max_write_rows` (10,000; decision 2), `servicenow_max_delete_rows` (1,000),
`servicenow_strict_writes` (false; decision 1). Not in this phase: `servicenow_optimistic` (HLD §10.2), `servicenow_commit_log_table`,
the routes `import_set` and `ire`, RETURNING, MERGE / ON CONFLICT, currency writes (until the contract test).

## 9. Tests

- Spikes: `spike_s1_rowid.test` (done), `spike_s2_single_writer.test`.
- Catch2: `sn_encode` over every kind; `sn_flush`: batch cuts (count, bytes, same `sys_id`, in-batch parent), re-queue at the head,
  re-send cap with halving, every row of §5.2, the skip rules, reconciliation of missing / repeated / contradictory ids, the error
  generator for every combination, verification.
- Mock SQL, one file per group of the 12 scenarios: autocommit flush; BEGIN…COMMIT order; ROLLBACK sends nothing; a failed statement
  (also mid-rows, also a binder-type error) and a closed connection send nothing of theirs; own writes invisible; business-rule rejection
  text; dropped connection → unknown, resolved by read-back for INSERT; read-only refusal; DELETE guards and caps; one writer database;
  parent/child insert and reference by display (with the injection and ambiguity cases); `work_notes` to the journal and only named
  columns sent (request log: exact body keys); MERGE / ON CONFLICT / RETURNING refused; Ctrl-C during a flush.
- Story `test/sql/stories/service_desk_writes.test`, on the mock and the real instance (records tagged
  `correlation_id = 'duckdb-sn-test:<run>'`, deleted at the end).
- Contract tests on the real instance (tagged records): `sysparm_input_display_value=true` reads a date-time in the user's time zone;
  a write to a read-only field is answered 200 and ignored; POST with an existing `sys_id`; DELETE of a missing record is 404; the
  currency write format; whether a non-admin user may use the Batch API (the existing batch contract test already runs as one).
- ThreadSanitizer: two connections committing at once.
