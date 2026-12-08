# duckdb-servicenow

A DuckDB extension that attaches a ServiceNow instance as a SQL catalog: every table your user may read
becomes a SQL table, and filters run on the instance where possible.

**Status:** reads with filter pushdown and parallel streams; `INSERT`, `UPDATE` and `DELETE` (sent at `COMMIT`), also through
import sets and IRE; an incremental mirror into any DuckDB database, DuckLake included; logins with a password, OAuth client
credentials, a browser sign-in (authorization code) or a JWT, optionally with a client certificate. Tested on DuckDB 2.0.1 and
1.5.6 against a mock ServiceNow, and against a real ServiceNow developer instance.

How it works inside: [docs/architecture.md](docs/architecture.md); why it behaves as it does: [docs/decisions.md](docs/decisions.md).

## Load it

Builds for DuckDB 2.0.1 and 1.5.6 (Linux x86-64 and ARM, macOS ARM, Windows x86-64) are published on DataZoo's
extension repository. These builds are not signed, so start DuckDB with `duckdb -unsigned`:

```text
INSTALL servicenow FROM 'http://get.erpl.io';
LOAD servicenow;
```

A release in DuckDB's community extensions (`INSTALL servicenow FROM community`) is under review.

To build it yourself (see [below](#build-and-test)), start the DuckDB CLI of the version you built against (the `duckdb`
submodule) in the repository directory with `duckdb -unsigned`, and load the file:

```sql
LOAD 'build/release/extension/servicenow/servicenow.duckdb_extension';

CREATE SECRET acme_login (TYPE servicenow, INSTANCE 'https://acme.service-now.com',
                          USERNAME 'svc_duckdb', PASSWORD '...');
ATTACH '' AS sn (TYPE servicenow, SECRET acme_login);

SELECT number, short_description, priority.display
FROM sn.incident
WHERE active AND priority.value IN ('1', '2')
ORDER BY number;
```

**Telemetry:** the extension sends anonymous usage events, the first one when it loads. To prevent all of
them, set the environment variable `DATAZOO_DISABLE_TELEMETRY=1` before you start DuckDB.

## Connect

| Provider | Options |
|---|---|
| `basic` (default) | `INSTANCE`, `USERNAME`, `PASSWORD` |
| `PROVIDER oauth_client_credentials` | `INSTANCE`, `CLIENT_ID`, `CLIENT_SECRET`, optional `OAUTH_SCOPE` |
| `PROVIDER oauth_authorization_code` | `INSTANCE`, `CLIENT_ID`, optional `CLIENT_SECRET` (none for a public client), `REDIRECT_URI` (default `http://localhost:65000/`), `OAUTH_SCOPE`; then `CALL servicenow_login(...)` |
| `PROVIDER oauth_jwt_bearer` | `INSTANCE`, `CLIENT_ID`, `CLIENT_SECRET`, `JWT_SUBJECT` (a `user_name`), `JWT_KEY_ID`, `PRIVATE_KEY_PATH` (absolute), optional `OAUTH_SCOPE` |
| any of them, for mTLS | `CLIENT_CERT_PATH` and `CLIENT_KEY_PATH` (absolute, both or neither; the key must belong to the certificate) |

- **`INSTANCE`** is the URL, the host name, or just the instance name (`acme`).
- **`ATTACH` is read-only** unless you add `READ_ONLY false`; deleting also needs `ALLOW_DELETE true`. See
  [Change records](#change-records).
- **`CREATE SECRET` does not check the login.** `servicenow_ping` does, with the same request `ATTACH` makes.
- **In a script,** take the password from the environment (DuckDB CLI): `PASSWORD getenv('SN_PASSWORD')`.
- **Behind a proxy,** set `HTTPS_PROXY` (and `NO_PROXY`) before you start DuckDB. For a private CA:
  `SET servicenow_ca_cert_file = '/path/ca.pem'`.
- **Rights the user needs:** read access to the tables you query, and to `sys_db_object` and `sys_dictionary`, where the
  column types come from; on recent releases also the roles `snc_platform_rest_api_access` (Table API) and, for a
  password login that is not a "Machine" user, `snc_basic_auth_api_access`. Without the latter, a correct password gets a 401.

**Sign in as yourself** (`oauth_authorization_code`): register an OAuth application on the instance with the redirect URI
`http://localhost:65000/` (exactly, with the slash), then sign in once in the browser that `servicenow_login` opens:

```sql
CREATE PERSISTENT SECRET me (TYPE servicenow, PROVIDER oauth_authorization_code, INSTANCE 'acme', CLIENT_ID '...');
CALL servicenow_login('me');               -- secret | instance | user | persisted | stored_in | url
```

The refresh token is stored in the secret, so later sessions need no login until it expires or is revoked; then every
query says `CALL servicenow_login('me')`. A catalog attached before the first login lists no tables until then. The login waits `servicenow_login_timeout` seconds (300) for the browser and
stops on Ctrl-C. **Without a browser on this machine** (a server, a notebook), log in in two steps, in the same DuckDB
process:

```text
SELECT url FROM servicenow_login('me', open_browser := false);
-- open the URL in any browser and sign in; it ends on http://localhost:65000/?code=...&state=..., which shows an error
-- page because nothing listens there: copy that address anyway
CALL servicenow_login('me', redirect_url := 'http://localhost:65000/?code=...&state=...');
```

The second step must follow within `servicenow_login_timeout` seconds. A program to open the browser can be set for the
whole database with `SET GLOBAL servicenow_login_browser_command = '/absolute/path'` (it gets the URL as its only
argument; never with `enable_external_access` off).
**DuckDB stores persistent secrets unencrypted** in `~/.duckdb/stored_secrets`; where that matters, use a temporary
`CREATE SECRET` and log in per session. Run one process at a time with a persistent secret whose refresh tokens rotate:
each refresh replaces the stored token.

**A service account with a key** (`oauth_jwt_bearer`): DuckDB signs a short JWT (RS256) with `PRIVATE_KEY_PATH` for every
token; the instance checks it against the certificate in a JWT verifier map (`JWT_KEY_ID`) and issues a token for the user
`JWT_SUBJECT`. The key file is read through DuckDB's file system (`enable_external_access` applies), checked at
`CREATE SECRET`, and never stored in the secret; an encrypted key is refused (`openssl pkey -in key.pem -out plain.pem`).

**mTLS**: add `CLIENT_CERT_PATH` and `CLIENT_KEY_PATH` to any secret; the certificate is presented on every connection to
the instance, the token endpoint included.

```sql
SELECT * FROM servicenow_ping('acme_login');

ATTACH '' AS it (TYPE servicenow, SECRET acme_login, INCLUDE ['incident', 'cmdb_ci*']);
SHOW TABLES FROM it;                                    -- only what INCLUDE lists ...
DESCRIBE it.problem;                                    -- ... but every table can be queried
SELECT * FROM servicenow_describe('it', 'incident');    -- ServiceNow types, references, labels
```

Without `INCLUDE`, `SHOW TABLES` lists every table by name (about 1.5 seconds for 6,800 tables on a developer instance). Columns are read when you
use a table, so `duckdb_columns()` and `information_schema.columns` show **one column `__` of type `UNKNOWN`** for tables
you have not used yet. Queries and `DESCRIBE` are always complete. With `INCLUDE` the listing is complete, too.

A field added in ServiceNow shows up after an hour, or at once after
`SELECT * FROM servicenow_refresh_metadata('sn', 'incident');`

## References and choices are structs

| Member | Reference (`caller_id`) | Choice (`priority`) |
|---|---|---|
| `value` | the `sys_id` | the stored code, **as text**: `'1'` |
| `display` | the name shown in ServiceNow | the label: `1 - Critical` |
| `link` | REST link to the record | `NULL` |

In list fields (`watch_list`) each member is an array. Currency fields have the members `amount` and `currency`.

```sql
SELECT count(*) FROM sn.incident WHERE priority.value IN ('1', '2');       -- the filter runs on the instance, DuckDB counts

SELECT i.number, u.name, u.email                                           -- join on the sys_id
FROM sn.incident i JOIN sn.sys_user u ON i.caller_id.value = u.sys_id
WHERE i.opened_at >= now() - INTERVAL 7 DAY;
```

Comparing the struct itself is the most common first mistake:

| You wrote | DuckDB says | Write |
|---|---|---|
| `priority = 1` | `Unimplemented type for cast (INTEGER -> STRUCT(...` | `priority.value = '1'` |
| `priority = '1 - Critical'` | `can't be cast to the destination type STRUCT(...` | `priority.display = '1 - Critical'` |
| `priority.value <= 2` | `Cannot compare values of type VARCHAR and type INTEGER_LITERAL` | `priority.value IN ('1', '2')` |
| `caller_id.name` | `Could not find key "name" in struct` | `caller_id.display`, or join `sn.sys_user` |
| `caller_id.value = 'Abel Tuter'` | `caller_id.value is the sys_id of the sys_user record, so 'Abel Tuter' matches nothing` | `caller_id.display = 'Abel Tuter'` |

## What runs on the instance

`EXPLAIN` shows the encoded query each scan sends; `none (reads the whole table)` means every row is
transferred and filtered in DuckDB.

| Sent to the instance | Done in DuckDB |
|---|---|
| `=`, `IN`, `BETWEEN` and ranges on numbers and times | casts and functions: `priority.value::INTEGER <= 2` |
| `active`, `NOT active` | `.display` of a dropdown: filter on `.value` |
| `=`, `IN`, `LIKE 'x%'`, `LIKE '%x%'` on text | `<>`, `<`, `>` on text; ranges and `LIKE` on `.value` |
| `=`, `IN` on `.value` | durations, joins, `count(*)` |
| `=`, `IN`, `LIKE` on `.display` of a reference: `caller_id.display = 'Abel Tuter'` | `.display` of a reference to a table that extends another (`cmdb_ci`, `incident`), unless you may read `display_override` in `sys_dictionary_override` |
| `IS NULL` | `ORDER BY ... LIMIT` on text: `number` |
| `ORDER BY ... LIMIT` by an integer or date-time, up to 1,000 rows with `OFFSET` | the same with `NULLS FIRST`, or with a filter DuckDB has to check |

The newest or oldest records are quick if they are sorted by a time and filtered by what the instance checks exactly: `active`, times,
numbers, and `.value` of a dropdown that stores numbers.

```sql
SELECT number, short_description, opened_at
FROM sn.incident
WHERE active AND priority.value IN ('1', '2')
ORDER BY opened_at DESC
LIMIT 10;
```

### Counts and sums on the instance

`count(*)` without a filter reads the `sys_id` of every record. `servicenow_aggregate` asks the instance instead, in one request:

```sql
SELECT priority.display, assignment_group.display, count
FROM servicenow_aggregate('sn', 'incident', query := 'active=true', group_by := ['priority', 'assignment_group'])
ORDER BY count DESC;
```

- `query` is an [encoded query](https://www.servicenow.com/docs/csh?topicname=c_EncodedQueryStrings.html&version=latest), as *Copy query* in a
  ServiceNow list gives it. Field names are checked, because ServiceNow ignores a condition on a field it does not know and counts everything.
- `sum`, `avg`, `min` and `max` take lists of fields and add columns such as `sum_reassignment_count`.
- A group can be a field of a referenced record. Its column name contains a dot, so quote it:
  `SELECT "caller_id.department".display, count FROM servicenow_aggregate('sn', 'incident', group_by := ['caller_id.department'])`.
- The instance computes a little differently from SQL: averages are rounded (4 digits for integers), texts that differ only in case or accents
  are one group, and sums of money have no currency. Minimum and maximum work for numbers, times, durations and money only.
- **The instance also counts records that row-level rules hide from you**, so a number can be higher than `count(*)` on the table. It also needs
  the right to aggregate the table.

If you may see all records anyway, plain SQL can use the same API. It then answers `count(*)`, `sum`, `min` and `max` of integers, and `min`
and `max` of times, grouped by integer, boolean or time columns. One other aggregate or group (`avg`, `priority.display`) sends the
whole query back to reading the records. `EXPLAIN` shows `SERVICENOW_AGGREGATE` when the instance does the work.

```sql
SET servicenow_aggregate_pushdown = true;
SELECT active, count(*), max(sys_updated_on) FROM sn.incident GROUP BY active;
RESET servicenow_aggregate_pushdown;
```

DuckDB re-checks a sent filter wherever the instance may be less strict, for example because it ignores
case. So the result is the same with and without sending it (`SET servicenow_pushdown = false` to compare),
with two exceptions: a value DuckDB cannot parse reads as NULL, but the instance does not call it empty; and where rights hide a
field in some records, it reads as NULL, but the instance still filters by the stored value. If you may not read a field at all,
a condition on it is an error (`may not filter`).

```sql
EXPLAIN SELECT number FROM sn.incident WHERE active AND short_description LIKE 'VPN%';
```

## Change records

```sql
ATTACH '' AS snw (TYPE servicenow, SECRET acme_login, READ_ONLY false);

BEGIN;
INSERT INTO snw.incident (short_description, urgency, caller_id, correlation_id)
VALUES ('Printer in hall 3 jams', {'display': '2 - Medium'},
        {'value': (SELECT sys_id FROM snw.sys_user WHERE user_name = 'admin')}, 'readme');
UPDATE snw.incident SET work_notes = 'The vendor is on the way' WHERE number = 'INC0010001';
COMMIT;

SELECT op, sys_id, status, verification, error_message FROM servicenow_last_commit();
```

- **Nothing is sent before `COMMIT`** (without `BEGIN`: the end of the statement), then in statement order with the Batch API,
  up to `servicenow_batch_size` (50) changes per call. `ROLLBACK`, a statement that fails and a closed connection send nothing of
  theirs. A transaction does not see its own changes: reads go to the instance.
- **Only the columns you name are sent.** ServiceNow's defaults and business rules decide the others; `NULL` clears a field.
  `work_notes` and `comments` add a journal entry. Date-times are sent in UTC, in whole seconds. Currency fields take
  `{'amount': 12.5, 'currency': 'EUR'}`, or `'currency': NULL` for the instance's currency. The instance reads them back
  converted to its reference currency (`price.amount` of 12.50 EUR may be 13.50, with `currency` NULL), so they are not
  verified; `fx_currency_instance` holds the amount as entered.
- **References, choices and lists are structs** here too: `{'value': '<sys_id>'}`, `{'value': '2'}`,
  `{'value': ['<sys_id>', ...]}`, or what a form shows: `{'display': 'Beth Anglin'}`, `{'display': '2 - Medium'}`. A name is
  looked up before anything is sent, compared as ServiceNow compares names; none or several matches are an error. A plain string such as `'46d44a...'`
  fails in DuckDB's cast ("can't be cast to the destination type STRUCT").
- **A new record gets its `sys_id` from the extension**, or from you (32 lowercase hex digits). Give it yourself to point to the
  record later in the same transaction, for example tickets under a new parent incident:
  `SET VARIABLE parent = replace(uuid()::VARCHAR, '-', '');` then insert the parent with `sys_id = getvariable('parent')` and the
  tickets with `parent_incident = {'value': getvariable('parent')}`. A record created earlier in the same transaction cannot be found by
  its name.
- **ServiceNow has no rollback.** If it rejects some changes, the others stay applied and `COMMIT` fails, for example:
  `ServiceNow rejected 13 of 50 changes; 37 were applied and stay applied (ServiceNow has no rollback). First rejected: ...`.
  `servicenow_last_commit()` has a row per change: `applied`, `rejected` (with ServiceNow's message), `skipped` (not sent, for
  example because an earlier change of the same record failed), or `unknown` when the answer was lost. Created and deleted records
  are then read back; what that cannot settle (updates, a `sys_id` you gave, a failed read) stays `unknown`: check those records
  before you run them again.
- **`verification`** says whether ServiceNow stored what was sent: `different` when a business rule or a calculated field (on
  `incident`, `priority` follows impact and urgency) changed it, or a field ACL ignored it, which ServiceNow does without an error.
  `SET servicenow_strict_writes = true` makes `COMMIT` fail then (the changes stay applied). `unverifiable`: at least one field
  (a journal, HTML or list field, or one missing from the answer) cannot be compared; the others matched.
- **Common mistakes:**

  | You wrote | DuckDB or the extension says | Write |
  |---|---|---|
  | `caller_id = '46d44a...'` | can't be cast to the destination type STRUCT / `a reference: write {'value': ...}` | `caller_id = {'value': '46d44a...'}` |
  | `urgency = '1'` | the same | `urgency = {'value': '1'}` or `{'display': '1 - High'}` |
  | `caller_id = {'value': (SELECT sys_id ... )}`, nothing found | `the struct has neither value nor display` | check the lookup; `caller_id = NULL` clears |
  | `DELETE FROM snw.incident` | `does not allow deletes` / `DELETE without WHERE` | an `ATTACH` with `ALLOW_DELETE true`, and a `WHERE` |
- **Refused before anything is sent:** `DELETE` without `ALLOW_DELETE true` or without `WHERE` (write `WHERE true` if you mean
  it), more than `servicenow_max_delete_rows` (1,000) deletes or `servicenow_max_write_rows` (10,000) changes per transaction,
  read-only columns, `RETURNING`, `MERGE` and `ON CONFLICT`, and `WRITE_ROUTES` other than `'table'` (import sets and IRE are not
  implemented yet).
- **One transaction writes to one database** (a DuckDB rule). Keep the outcome locally after the `COMMIT`:

```sql
CREATE TABLE commit_log AS SELECT * FROM servicenow_last_commit();   -- in your own database

ATTACH '' AS snd (TYPE servicenow, SECRET acme_login, READ_ONLY false, ALLOW_DELETE true);
DELETE FROM snd.incident WHERE correlation_id = 'readme';
```

## Write through import sets and IRE

Where the platform team wants its transform maps or the CMDB's identification rules to decide, `WRITE_ROUTES` sends writes there:

```sql
ATTACH '' AS sng (TYPE servicenow, SECRET acme_login, READ_ONLY false,
  WRITE_ROUTES {'u_imp_duckdb_incident': {'route': 'import_set'},
                'cmdb_ci_computer': {'route': 'ire', 'data_source': 'DuckDB'}});

INSERT INTO sng.u_imp_duckdb_incident (u_correlation_id, u_short_description)
VALUES ('PO-4500012345', 'SAP: delivery is late');
SELECT route, status, transform_status, target_table, target_sys_id FROM servicenow_last_commit();

INSERT INTO sng.cmdb_ci_computer (name, serial_number, ram) VALUES ('lnx-sap-01', 'VMW-4711', 16384);
SELECT transform_status, target_sys_id, ire_result->>'$.operation' FROM servicenow_last_commit();
```

- **Import sets:** you insert into the **staging table**; its transform map decides whether a record is created or updated
  (coalesce) and how fields map. `transform_status` says `inserted`, `updated`, `ignored`, `skipped` or `error`; `target_table`
  and `target_sys_id` name the record written. Staging rows are only inserted. Rows the map ignored fail `COMMIT` under
  `servicenow_strict_writes`. The user needs the roles `import_set_loader` and `import_transformer`.
- **IRE:** `INSERT` gives the CI's class and identifying fields (name, serial number, ...), and IRE finds or creates the CI
  (`INSERT`, `UPDATE` or `NO_CHANGE`); `UPDATE ... WHERE` updates the CIs it matches by their `sys_id`, each with its own class. IRE
  does not delete: retire with `install_status`. The data source must be a choice of `cmdb_ci.discovery_source`.
- Each of these changes is one call, in statement order. When an answer is lost, the change is `unknown`, nothing after it is
  sent, and nothing is repeated: check by the coalesce or identifying fields first.
- Without a route, a staging table is written with the Table API like any table.

## Mirror a table into a local database

```sql
ATTACH ':memory:' AS lake;   -- in practice a database file, DuckLake or MotherDuck
CALL servicenow_sync('sn', 'incident', target := 'lake.main.incident', query := 'active=true',
                     fields := ['number', 'short_description', 'state', 'assigned_to']);
SELECT mode, inserted, updated, deleted, deletes_by, note FROM lake._servicenow.sync_runs ORDER BY started;
```

- **The first run loads everything; later runs read what changed** since the last one (`sys_updated_on`, minus an overlap of
  one hour by default, `overlap := INTERVAL ...`), and replace those records by `sys_id`. A run is one transaction on the target
  (in DuckLake: one snapshot with all its changes, after a small one that claims the target) and **commits on its own**, so it is refused inside `BEGIN ... COMMIT`. One run per target at a time;
  a target is bound to one instance, user, table, query and field list, and a table that is not a mirror is never taken over.
  The user is the one the secret logs in as: `USERNAME`, the client id, `JWT_SUBJECT`, or who signed in with `servicenow_login`.
- **Deleted records** (`deletes := 'auto'`): from `sys_audit_delete` where the user may read it, otherwise by comparing the
  `sys_id`s of the mirror with the instance (`note` says so; reading `sys_audit_delete` makes runs cheaper). A comparison also
  removes records the user can no longer see, and fetches records missing from the mirror. A run that would remove more than
  5 % of the mirror (at least 100 records) is refused; `max_delete := <n>` allows it. Records that leave `query` (closed under
  `active=true`) are removed. `deletes := 'audit' | 'reconcile' | 'none'` choose explicitly. Even with a readable audit,
  `auto` compares every 7 days, because the audit misses some deletes (tables without delete audit, cleanup jobs);
  `reconcile_every := INTERVAL 1 DAY` changes that, `reconcile_every := NULL` turns it off.
- **Schema changes:** a field added in ServiceNow becomes a column, filled for every record in that run; a changed type stops the
  run (`full := true` loads anew); a field that is gone keeps its column. The same target only takes the same table, query and fields.
- **State** is kept in the target database: `_servicenow.sync_state` and `_servicenow.sync_runs` (also failed runs).

## Encoded queries, choice lists and the REST API

**`servicenow_query(catalog, table, encoded_query)`** reads the records of an encoded query, with the columns of the table. Paste a
filter from a ServiceNow list (*Copy query*) as it is; how the list was sorted does not matter. `^NQ` (a new query, OR'ed with
the ones before) works, and a `WHERE` on the result applies to all of it and is sent too.

```sql
SELECT number, priority.display, category.display
FROM servicenow_query('sn', 'incident', 'active=true^priority=1^ORpriority=2^NQcategory=network^ORDERBYDESCsys_updated_on')
WHERE opened_at >= now() - INTERVAL 30 DAY;
```

Field names and operators are checked as in `servicenow_aggregate`: ServiceNow would ignore a condition it cannot read and return
every record.

**`servicenow_choices(catalog, table, field)`** lists a dropdown's entries as a form of the table shows them: `value`, `label`,
`sequence`, `inactive`, `dependent_value`, `language`, and `defined_on`. A table may have a list of its own for a field it inherits
(`incident` has one for `state`); otherwise the list of the nearest table it extends counts (`task` for `priority`). Every language
comes, and a dependent list (`subcategory`) has one entry per value of the field it depends on: pick one language, and
`dependent_value` too, before you join, or each ticket is counted more than once.

```sql
SELECT c.label AS state, count(i.number) AS tickets                       -- also states without tickets
FROM servicenow_choices('sn', 'incident', 'state') c
LEFT JOIN sn.incident i ON i.state.value = c.value AND i.active
WHERE NOT c.inactive AND c.language = 'en'
GROUP BY c.sequence, c.label ORDER BY c.sequence;
```

**`servicenow_request(catalog, method, path, body := ..., params := MAP {...})`** makes one call of the instance's REST API with the
login of the `ATTACH`, for what the catalog has no table for. It returns `http_status`, `headers` and `body` (JSON). An error of the
instance is a row with its status, not an exception.

```sql
SELECT http_status, body->'$.result'
FROM servicenow_request('sn', 'GET', '/api/now/table/sys_user_group',
                        params := MAP {'sysparm_query': 'active=true', 'sysparm_fields': 'name,manager', 'sysparm_limit': '5'});
```

- The path starts with `/api/`; the query string goes into `params`, which are encoded for you.
- Header names are lower-case (`map_extract_value(headers, 'content-type')`). A body that is not JSON, such as the HTML page of a proxy,
  comes as a JSON string: `body->>'$'`.
- `POST`, `PUT` and `PATCH` need an `ATTACH ... (READ_ONLY false)`, `DELETE` also `ALLOW_DELETE true`, as does a Batch API call
  (`/api/now/v1/batch`) that holds a `DELETE`. What a scripted REST API does with a `POST` is up to its script. They are sent when the query
  runs, not at `COMMIT`, and repeated only after a 429, which the instance refused before doing anything; `ROLLBACK` does not undo
  them. `EXPLAIN` sends nothing.
- A request that failed on the way, or that the instance answered with 401, is not repeated if it could change something: check
  before you send it again. Each mention of the call in a query is a call of its own.

## Large tables and nightly loads

- **Name the columns you need.** ServiceNow takes time per field. On a developer instance, 1,000 records of `cmdb_ci` took
  1 second with 5 fields, 6 seconds with all of them, and 10 seconds when the `.display` members were read too.
- **A join reads both tables.** `JOIN sn.sys_user u ON i.caller_id.value = u.sys_id` reads `sys_user` as far as its own
  filters allow: the extension takes no join keys from DuckDB. For a name, `i.caller_id.display` needs no join; for other fields
  of the user, filter `sn.sys_user` as well, or join a local copy.
- **Read `.display` only where you show it.** A display value costs the instance about twice a value and halves the page.
  `count(caller_id)` and `caller_id IS NULL` need no display (the extension reads the value), but `SELECT caller_id` does;
  write `caller_id.value` when the name is not needed. `count(DISTINCT ...)` together with other aggregates is planned
  differently by DuckDB and still reads the display of the reference columns it counts.
- **Two requests at a time by default**, once more than about four seconds of reading remain. `SET servicenow_max_streams = 4`
  allows more: 134,000 records with 5 fields, one of them a reference, took 198 s with one request at a time, 99 s with two
  and 55 s with four (40 s when no `count(DISTINCT ...)` is mixed in, see below). Ask
  the instance's administrator first, because other integrations share the same capacity.
- **The limit applies to all reads of one instance in one DuckDB process together.** Two jobs at the same time each have
  their own. The extension asks for less when the instance throttles it or answers much more slowly.
- **A throttled read is repeated up to 5 times** (`servicenow_max_retries`). After that the statement fails, and an `INSERT`
  leaves the local table as it was, so you can run it again.
- **Rows arrive in no particular order** unless you use `ORDER BY` or `servicenow_max_streams = 1`.
- **A scan is not a snapshot.** A record created, changed or deleted while the scan runs may appear in its old state, its new
  state or not at all. Incremental loads therefore need an overlap longer than the longest load.

All settings: `SELECT name, value, description FROM duckdb_settings() WHERE name LIKE 'servicenow%';`

**A local copy that follows ServiceNow.** Use a database file (`duckdb -unsigned servicenow.duckdb`); without one, the copy is
gone when DuckDB exits. Each night is a new session: run `LOAD`, `CREATE SECRET` and `ATTACH` again first, and start the script
with `-bail`, so that it stops at the first error.

```sql
-- once
CREATE TABLE incident_copy (sys_id VARCHAR PRIMARY KEY, number VARCHAR, title VARCHAR, sys_updated_on TIMESTAMPTZ);
```

```sql
-- every night, also the first: a day back, because a record changed during the last load may have been read before the change
SET VARIABLE since = (SELECT coalesce(max(sys_updated_on) - INTERVAL 1 DAY, TIMESTAMPTZ '1970-01-01 00:00:00+00') FROM incident_copy);
INSERT OR REPLACE INTO incident_copy
SELECT sys_id, number, short_description, sys_updated_on FROM sn.incident
WHERE sys_updated_on >= getvariable('since');     -- with a subquery here, the whole table would be read
```

Deleted records do not show up as changes. This reads the `sys_id` of every record, so run it weekly for a large table:

```sql
-- deletes from the local copy only, and nothing if more than 5 % would go: then check the user's roles first
CREATE OR REPLACE TEMP TABLE current_ids AS SELECT sys_id FROM sn.incident;
DELETE FROM incident_copy
WHERE sys_id NOT IN (SELECT sys_id FROM current_ids)
  AND (SELECT count(*) FROM incident_copy ANTI JOIN current_ids USING (sys_id)) <= 0.05 * (SELECT count(*) FROM incident_copy);
```

Adjust the 5 % to your table. Records newly hidden from the user count as deleted, too, as long as they stay below it.

## Check your data

- **Missing rows or columns full of NULL can be a rights problem.** ServiceNow hides records and fields the
  user may not read, without an error. Compare `SELECT count(*)` with the number of records an administrator sees in the ServiceNow list.
- **Empty values are NULL, also in text columns.** Use `IS NULL`; `= ''` finds nothing.
- **Values that do not parse are NULL and logged.** Ask for them in the same connection as the load.

```sql
SELECT count(*) FROM sn.incident WHERE assigned_to IS NULL;
SELECT * FROM servicenow_conversion_failures();
```

## Build and test

```bash
git submodule update --init --recursive
export VCPKG_TOOLCHAIN_PATH=<vcpkg>/scripts/buildsystems/vcpkg.cmake
GEN=ninja make release       # always through make: a bare ninja stamps the wrong DuckDB version
make test                    # every offline suite
make sanitize tsan           # the native suites under ASan and UBSan, the concurrent ones under TSan (locally, not in CI)
make pdi_contract test_pdi   # against a real instance (.env, see .env.example)
```

| Suite | Location |
|---|---|
| Pure logic, property tests (Catch2) | `test/cpp/` |
| SQL against the mock | `test/sql/mock/` |
| End-user stories | `test/sql/stories/` |
| TLS, mTLS, proxies, cancellation, logins through a stock CLI | `mock/e2e/` |
| Mirror into DuckLake through a stock CLI | `scripts/stock_ducklake.sh` |
| Against a real instance | `test/sql/pdi/` |
| API assumptions, mock and real instance | `mock/contract/` |
| ServiceNow mock (Flask + DuckDB) | `mock/` |

## License

Business Source License 1.1, see [LICENSE](LICENSE).
