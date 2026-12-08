# Staged writes on the Table route

`INSERT`, `UPDATE` and `DELETE` on an attached instance are staged in the DuckDB transaction and sent to ServiceNow at
COMMIT, in statement order, through the Batch API. ServiceNow has no rollback, so COMMIT reports the outcome of every
change in `servicenow_last_commit()` and fails closed: a change whose outcome is not known is never called applied or not
sent. This note covers the Table route. The `import_set` and `ire` routes use the same staging and flush; see
`mirror-governed-writes.md`.

## What a user can do

```sql
ATTACH 'acme.service-now.com' AS snw (TYPE servicenow, READ_ONLY false);              -- writable; deletes still refused
INSERT INTO snw.incident (short_description, caller_id, urgency)
  VALUES ('Printer on floor 3 jams', {'display': 'Abel Tuter'}, {'value': '2'});
UPDATE snw.incident SET assigned_to = {'value': '46d44a…'}, work_notes = 'taken over' WHERE number = 'INC0010042';
BEGIN; UPDATE …; INSERT …; COMMIT;                                         -- sent at COMMIT, in statement order
SELECT * FROM servicenow_last_commit();                                    -- one row per change
ATTACH 'acme.service-now.com' AS snd (TYPE servicenow, READ_ONLY false, ALLOW_DELETE true);
DELETE FROM snd.incident WHERE correlation_id = 'import-2026-12';
```

Nothing goes to ServiceNow before COMMIT (autocommit: the end of the statement). ROLLBACK, a failed statement, and a closed
connection send nothing of what they staged. SELECTs in the same transaction read the instance and do not see staged
changes. The README says this prominently.

## 1. Row identity (spike S-1)

`SnTable` declares the virtual column `rowid`, type **VARCHAR**, under `COLUMN_IDENTIFIER_ROW_ID`, and lists it as the
row-id column. The scan emits the record's `sys_id` for it (it always asks for `sys_id`). Table functions keep no row id.
The sinks take the row-id position from the logical operator: the last projection column for UPDATE, `op.expressions[0]`
for DELETE. The scan function does not declare late materialization, so DuckDB never asks it for rows by row id.

## 2. Staging

- `SnTransaction` (one per attached catalog and DuckDB transaction) owns the staged changes and a flag "a DML statement ran
  on this catalog" (set also when it matched no rows).
- Sinks `SERVICENOW_INSERT`, `SERVICENOW_UPDATE`, `SERVICENOW_DELETE` (not parallel) stage into a **statement-local
  buffer** and append it to the transaction in `Finalize`. A statement that fails at row 500 leaves nothing behind, also for
  error types that do not invalidate a DuckDB transaction (binder and some others: `ErrorInvalidatesTransaction`). They
  return the row count like DuckDB's own DML.
- A change: `{table, op, sys_id, fields (name → encoded text, in column order), field kinds}`. INSERT and UPDATE hold
  **only the columns the statement names**: INSERT uses `column_index_map` and leaves out every column not listed, so the
  instance's defaults and business rules apply (an explicit `NULL` is sent as `""`, which clears); UPDATE holds the SET
  columns.
- **Refused when the statement is planned**, before a row is read:
  - a read-only ATTACH: "'sn' is attached read-only. To change records, attach the instance once more for writing:
    ATTACH '<instance>' AS sn_write (TYPE servicenow, SECRET <secret>, READ_ONLY false)" (as `servicenow_request` says it);
  - DELETE without `ALLOW_DELETE true` (same pattern);
  - DELETE **without WHERE**: "DELETE without WHERE would remove every incident record you can see; write WHERE true if
    you mean that". Only the DELETE's own WHERE counts (the filter directly below it), not a filter elsewhere in the plan
    such as in `DELETE ... USING (SELECT ... WHERE ...)`. The check runs before DuckDB's optimizer folds `WHERE true` away,
    and also on the physical plan when the optimizer is off and for prepared statements;
  - a route in `WRITE_ROUTES` that is not `table`, `import_set` or `ire` (an ATTACH error);
  - read-only columns (dictionary `read_only`, and `sys_created_*`, `sys_updated_*`, `sys_mod_count`, `sys_class_name`),
    except `sys_id` on INSERT. INSERT without a column list targets every column and fails on the first read-only one,
    with the advice `INSERT INTO sn.incident BY NAME SELECT …` or a column list;
  - `UPDATE … SET sys_id`; `RETURNING` (the outcome is known only after COMMIT; the README shows how to read records back
    by `sys_id`); `MERGE INTO` and `INSERT … ON CONFLICT` (`PlanMergeInto` is overridden: by default DuckDB would route
    MERGE into our INSERT, UPDATE and DELETE sinks; on 1.5.6 ON CONFLICT reaches `PlanInsert` with an `action_type`);
  - a reference or choice column set from a plain VARCHAR where the cast reaches the planner (UPDATE SET, INSERT …
    SELECT): "caller_id is a reference: write {'value': '<sys_id>'} or {'display': 'Abel Tuter'}". `INSERT … VALUES
    ('46d4…')` fails earlier in DuckDB's binder with its own cast error; the README shows the struct syntax next to it.
- **Refused while staging:** values that cannot be encoded (§3); `{'value': NULL}` (write NULL to clear a field); an INSERT
  `sys_id` that is not 32 lowercase hex digits; an UPDATE that matches the same record twice (`UPDATE … FROM`): "UPDATE
  would change incident <sys_id> twice; make the join match one row per record"; more than `servicenow_max_write_rows`
  (default 10,000) changes per transaction, or more than `servicenow_max_delete_rows` (1,000) deletes, each with the SET
  that raises it. Rows beyond a cap are counted, not staged, so the error states the real total. More than 256 MB of staged
  text (checked per row), and a single record too large for one request (§5.1), are refused too.
- The dictionary's `max_length` is not checked while staging. The instance does not enforce it the same way for every
  type, and `verification` (§5.3) shows a value the instance cut.

## 3. Encoding (`sn_encode`; the table is derived from `LogicalTypeOf`)

| Kind | Column type | Sent (`sysparm_input_display_value=false`) |
|---|---|---|
| text, journal, GUID, … | VARCHAR | as is (`work_notes = 'x'` adds a journal entry, A-19) |
| integer, longint | INTEGER, BIGINT | decimal digits |
| decimal, float | DOUBLE | shortest text that reads back as the same double, **fixed notation** (no `1e+21`); NaN/∞ refused |
| boolean | BOOLEAN | `true` / `false` |
| date-time | TIMESTAMPTZ | UTC `YYYY-MM-DD HH:MM:SS`; fractions cut off. A TIMESTAMP literal is converted by DuckDB with the session `TimeZone` |
| date / time | DATE / TIME | `YYYY-MM-DD` / `HH:MM:SS` |
| duration | INTERVAL | `1970-01-01 00:00:00` plus the interval, computed in seconds; months, negative and out-of-range intervals refused |
| currency | STRUCT(amount, currency) | `amount` (in the instance's currency) when `currency` is NULL, else `CODE;amount`; the code must be three upper-case letters (A-26). An amount of NULL is refused; set the column to NULL to clear it |
| reference, choice | STRUCT(value, display, link) | `value` if set; else `display`, resolved first (§4); `link` ignored |
| list | STRUCT(value LIST, display LIST, link LIST) | `value` elements joined by commas (an element with a comma refused); a display-only list refused |
| any | NULL | `""` (clears the field) |

A Catch2 test runs `sn_encode` over every `SnKind` and its `LogicalTypeOf`, so the table cannot drift from the catalog's
types.

Currency: the instance stores any other format as 0 without an error, so the code is checked before sending. The instance
reads a currency back converted to its reference currency, so a currency write is `unverifiable` (§5.3).

## 4. Reference and choice by display: resolved by the extension, while staging

The extension does not send such rows with `sysparm_input_display_value=true`. That flag applies to every field of the
request (a date-time would be read in the user's time zone and format), and for a name that several records share, the
instance picks one without a word.

- reference `{'display': 'Abel Tuter'}`: a GET on the referenced table, `<display field>=Abel Tuter`, fields `sys_id`,
  limit 2. The value passes the literal check of filter pushdown first (no `^`, `@`, line breaks, `javascript:`, not
  `NULL`); otherwise: "write {'value': '<sys_id>'}". None found → "no sys_user has name 'Abel Tutr' (caller_id looks up
  sys_user.name)"; two → "several sys_user records have name 'Abel Tuter'; write {'value': '<sys_id>'} to name one". If the
  display field is not certain (`ShownField` is empty), the value is refused.
- choice `{'display': 'In Progress'}`: the label in the field's choice list (nearest table, as `servicenow_choices`),
  active entries, any language, case-insensitive; exactly one value, otherwise an error with the labels.
- Lookups are cached per statement. A record staged earlier in the same transaction cannot be found by its name: give its
  `sys_id`.

## 5. Flush at COMMIT

`CommitTransaction` takes the transaction out of its map under the lock, releases the lock and flushes. It **catches every
exception** (interrupts included), always publishes `servicenow_last_commit()`, and returns `ErrorData`: DuckDB marks a
transaction whose commit failed as rolled back without calling `RollbackTransaction`. DuckDB shows
`Failed to commit: <text>`, whatever the exception type.

Pure `sn_flush` (Catch2) holds the plan and the state of every change; a thin executor in `src/ext` owns the `SnClient`.

### 5.1 Batches

Each change is one sub-request of the Batch API (`POST /api/now/v1/batch`) with a unique id: `POST /api/now/table/<t>`
(body with the `sys_id`), `PATCH /api/now/table/<t>/<sys_id>`, `DELETE /api/now/table/<t>/<sys_id>`, with
`sysparm_fields=sys_id,<written fields>`, `sysparm_exclude_reference_link=true`. A batch is **a prefix of the changes not
yet sent**, cut where the next change

- would make the whole request longer than `servicenow_batch_size` (default 50) sub-requests or 4 MB,
- touches a `sys_id` already in the batch, or
- points to (reference or list value) a `sys_id` that an INSERT in the same batch creates.

So no two changes of one batch depend on each other, and the design does not rely on the order in which the instance runs
the sub-requests of a batch. A change that was not run (sub-request 429, listed in `unserviced_requests`) goes back to the
head of the queue. It is sent again at most `servicenow_max_retries` times, with the batch size halved each time; then it
is `skipped`.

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
| the batch call answers 4xx (nothing ran), 401 included | every change of it `skipped`, with the instance's text and advice; the flush stops. A write is never sent again after a 401 |
| the batch call answers 429 | nothing ran: `SnClient` repeats it after `Retry-After` |
| never sent: the flush stopped, the query was cancelled between batches, or an earlier change of the same `sys_id`, or the INSERT it points to, did not end `applied` | `skipped` |

After the flush, each `unknown` INSERT and DELETE is resolved by one GET of its `sys_id` (repeatable, 10-second deadline):

- INSERT found → `applied`, unless the user gave the `sys_id` (the record may have existed before): then it stays
  `unknown`. INSERT not found → `rejected`.
- DELETE not found → `applied`.
- A 404 can also mean a record hidden from this user; the texts say so.

The row says that the outcome was read back. PATCH stays `unknown`. On the commit path, a write that failed in transport is
reported as such and is never turned into an interrupt.

### 5.3 What the instance stored

The sub-request answer echoes the written fields. For text, integer, boolean, date, time, date-time, and the `value` of
references and choices, the echo is compared with what was sent (integers exactly, also beyond 2^53). Journal, HTML,
translated text, script fields, lists and currency are `unverifiable`, as is a field missing from the echo.
`servicenow_last_commit().verification` is `matched`, `different` or `unverifiable` (NULL when not applied). For
`different`, `error_message` names the fields ("ServiceNow stored a different value for priority: a business rule, a
calculated field or a field ACL decided"); `error_detail` holds `[{field, sent, stored}]`, redacted and at most 4 KB.
COMMIT succeeds, unless `SET servicenow_strict_writes = true`: then it fails with "ServiceNow stored 3 of 50 changes
differently than sent; all 50 stay applied, do not run them again. See servicenow_last_commit()."

### 5.4 COMMIT errors

One generator in `sn_flush`, table-tested (`test/cpp/test_flush.cpp` holds every text verbatim). The worst outcome comes
first, in its own words; every other count follows.

- unknown: `The outcome of 5 changes is unknown (connection lost during flush: ...): check the records before retrying. Of the others, 37 were applied and stay applied, 3 were rejected and 5 were skipped (not sent). See servicenow_last_commit().`
- nothing could be sent: `COMMIT could not reach ServiceNow, so nothing was sent: <why>. Of 2 changes, 2 were skipped (not sent). See ...`
- a refused batch call: `ServiceNow refused the batch request, so the changes in it did not run: <instance's text>. Of 3 changes, 1 was applied and stays applied (ServiceNow has no rollback), 1 was rejected and 1 was skipped (not sent). See ...`
- cancelled: `COMMIT was cancelled. Of 3 changes, 1 was applied and stays applied (ServiceNow has no rollback) and 2 were skipped (not sent). See ...`
- rejected: `ServiceNow rejected 13 of 50 changes; 37 were applied and stay applied (ServiceNow has no rollback). First rejected: update of incident <sys_id>: Operation Failed (<detail>). See servicenow_last_commit().` With nothing applied: `...; none was applied.`
- skipped only: `2 of 5 changes were skipped (not sent); 3 were applied and stay applied (ServiceNow has no rollback). First skipped: ...`
- strict, stored differently: `ServiceNow stored 3 of 50 changes differently than sent; all 50 stay applied, do not run them again. See ...`

The cause of a lost batch is redacted. Only transport errors are called "connection lost".

## 6. `servicenow_last_commit()`

Connection-local. Replaced by every COMMIT of a transaction that ran a DML statement on a ServiceNow catalog (empty when it
changed nothing), kept otherwise, so reading it does not clear it. It is copied when the query runs, not when it is bound,
so a prepared query shows the latest COMMIT. The log is published on every path, also when COMMIT could not create its
client (then `instance` is NULL and every change is `skipped`).

Columns: `seq`, `instance`, `table_name`, `op` (`insert|update|delete`), `route` (`table|import_set|ire`), `sys_id`,
`status` (`applied|rejected|unknown|skipped`), `verification`, `http_status`, `error_message`, `error_detail`,
`transform_status`, `ire_result`, `target_table`, `target_sys_id`. The last four are NULL on the Table route; see
`mirror-governed-writes.md`.

## 7. One writer per transaction (spike S-2)

DuckDB refuses a second modified database in one transaction for any catalog. Writing ServiceNow and a local table in one
transaction fails with DuckDB's error; the README shows "write to ServiceNow, COMMIT, then store `servicenow_last_commit()`
locally".

## 8. Settings

`servicenow_batch_size` (50; 1…100), `servicenow_max_write_rows` (10,000), `servicenow_max_delete_rows` (1,000),
`servicenow_strict_writes` (false), `servicenow_max_retries` (5; also the re-send cap of §5.1).

Not built: optimistic concurrency (the Table API has no conditional PATCH; see `docs/assumptions.md`), a persistent commit-log table, RETURNING,
MERGE / ON CONFLICT.

## 9. Tests

- Spikes: `spike_s1_rowid.test`, `spike_s2_single_writer.test`.
- Catch2: `sn_encode` over every kind; `sn_flush`: batch cuts (count, bytes, same `sys_id`, in-batch parent), re-queue at
  the head, re-send cap with halving, every row of §5.2, the skip rules, reconciliation of missing / repeated /
  contradictory ids, the error generator for every combination, verification.
- Mock SQL (`test/sql/mock/write_*.test`): autocommit flush; BEGIN…COMMIT order; ROLLBACK sends nothing; a failed statement
  (also mid-rows, also a binder-type error) and a closed connection send nothing of theirs; own writes invisible;
  business-rule rejection text; dropped connection → unknown, resolved by read-back for INSERT; read-only refusal; DELETE
  guards and caps; one writer database; parent/child insert and reference by display (with the injection and ambiguity
  cases); `work_notes` to the journal and only named columns sent (request log: exact body keys); MERGE / ON CONFLICT /
  RETURNING refused; Ctrl-C during a flush; currency.
- Story `test/sql/stories/service_desk_writes.test`, on the mock and on a developer instance (records tagged
  `correlation_id = 'duckdb-sn-test:<run>'`, deleted at the end).
- Contract tests on a developer instance with tagged records (`test_write_outcomes.py`, `test_currency_write.py`): a write
  the instance does not store is answered 2xx and the echo shows what is stored; DELETE of a missing record is 404; a batch
  answer names every sub-request once; the currency write format (A-24, A-26). A user without admin rights may use the
  Batch API.
- ThreadSanitizer: two connections committing at once.
