<h1 align="center">DuckDB ServiceNow</h1>
<p align="center"><strong>Query, change and mirror ServiceNow with SQL</strong></p>

<p align="center">
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-BSL%201.1-blue.svg" alt="License: BSL 1.1"></a>
  <a href="https://duckdb.org/community_extensions/extensions/servicenow"><img src="https://img.shields.io/badge/DuckDB-2.0.1%20%7C%201.5.6-green.svg" alt="DuckDB 2.0.1 | 1.5.6"></a>
  <a href="https://github.com/DataZooDE/duckdb-servicenow/actions/workflows/MainDistributionPipeline.yml"><img src="https://github.com/DataZooDE/duckdb-servicenow/actions/workflows/MainDistributionPipeline.yml/badge.svg?branch=main" alt="Build"></a>
  <img src="https://img.shields.io/badge/platforms-Linux%20%7C%20macOS%20%7C%20Windows-lightgrey.svg" alt="Linux | macOS | Windows">
  <a href="#-claude-code-plugin"><img src="https://img.shields.io/badge/Claude_Code-skills_plugin-8A2BE2.svg" alt="Claude Code skills plugin"></a>
</p>

A DuckDB extension that attaches a ServiceNow instance as a SQL catalog. Every table your user may read becomes a SQL
table: filter, join and aggregate it with DuckDB, change records in a transaction, or keep an incremental copy in your own
database or DuckLake. Filters run on the instance where possible.

## 🚀 Quick start

```sql
INSTALL servicenow FROM community;
LOAD servicenow;

CREATE SECRET acme_login (TYPE servicenow, INSTANCE 'https://acme.service-now.com',
                          USERNAME 'svc_duckdb', PASSWORD getenv('SN_PASSWORD'));
SELECT * FROM servicenow_ping('acme_login');            -- checks the login, with the request ATTACH makes

ATTACH 'acme.service-now.com' AS sn (TYPE servicenow);

SELECT number, short_description, priority.display
FROM sn.incident
WHERE active AND priority.value IN ('1', '2')
ORDER BY number;
```

`getenv` is a function of the DuckDB CLI: set `SN_PASSWORD` before you start it (a password typed into the CLI is saved in
`~/.duckdb_history`). In Python, read it with `os.environ['SN_PASSWORD']` and put it into the statement, doubling any single quote.

## ✨ Key features

### 🔎 Read
- **Every table is a SQL table**, with ServiceNow's types: references and choices are structs (`caller_id.display`, `priority.value`)
- **Filters run on the instance** (`=`, `IN`, ranges, `LIKE`, `IS NULL`, references by name), and `EXPLAIN` shows what is sent
- **Top-N on the instance**: the newest ten incidents are one small request
- **Parallel streams** for large tables, throttled when the instance is busy
- **Counts and sums computed by ServiceNow** with `servicenow_aggregate`
- **Record history** from ServiceNow's audit, for process analysis, only for records and fields you may read
- **Attachments** as bytes, on to `read_csv`; **knowledge articles** as text, without hidden text

### 📝 Write
- **`INSERT`, `UPDATE`, `DELETE` sent at `COMMIT`**, in batches, with a row per change in `servicenow_last_commit()`
- **Checks what ServiceNow stored**: business rules and field ACLs that changed a value show up as `different`
- **Guard rails**: read-only by default, deletes need `ALLOW_DELETE`, limits per transaction
- **Import sets and IRE** for writes that go through transform maps or the CMDB's identification rules

### 🪞 Mirror
- **`servicenow_sync`** keeps a copy in any DuckDB database or DuckLake: changed records, new fields and deleted records
- **One transaction per run**, with its history in `_servicenow.sync_runs`, so a nightly job is a short SQL script run by cron

### 🔐 Logins
- **Password, OAuth client credentials, browser sign-in or JWT**, optionally with a client certificate (mTLS)
- **`ATTACH 'acme.service-now.com'`** finds the secret for the instance; credentials go only to that instance

### 🧰 When SQL is not enough
- **Encoded queries** pasted from a ServiceNow list: `servicenow_query`
- **Choice lists** as a form shows them: `servicenow_choices`
- **Any REST API** of the instance with the same login: `servicenow_request`

### ✅ Tested
- **DuckDB 2.0.1 and 1.5.6** on Linux, macOS and Windows
- **Against a mock ServiceNow and a real instance**; every SQL block in this README runs in the test suite

## 📋 Contents

- [Claude Code plugin](#-claude-code-plugin)
- [Install](#-install)
- [Connect](#-connect)
- [References and choices are structs](#-references-and-choices-are-structs)
- [Check your data](#-check-your-data)
- [What runs on the instance](#-what-runs-on-the-instance)
- [Change records](#-change-records)
- [Write through import sets and IRE](#-write-through-import-sets-and-ire)
- [Mirror a table into a local database](#-mirror-a-table-into-a-local-database)
- [Encoded queries, choice lists and the REST API](#-encoded-queries-choice-lists-and-the-rest-api)
- [Record history](#-record-history)
- [Attachments](#-attachments), [catalog request variables](#-catalog-request-variables) and the [knowledge base](#-knowledge-base)
- [Large tables](#-large-tables)
- [Settings](#-settings) and [Functions](#-functions)
- [Build and test](#-build-and-test)
- [Documentation](#-documentation)
- [Telemetry](#-telemetry) and [License](#-license)

## 🤖 Claude Code plugin

An AI assistant writes better ServiceNow SQL when it knows this extension. The repository ships a
[Claude Code](https://claude.com/claude-code) plugin with five skills, checked against the extension in its test suite:
every function, parameter, setting and `ATTACH` option they name exists, and their SQL runs.

```text
/plugin marketplace add DataZooDE/duckdb-servicenow
/plugin install servicenow@duckdb-servicenow
```

| Skill | Covers |
|---|---|
| `servicenow-connect` | install, secrets and logins, `ATTACH` by host, the rights the ServiceNow user needs, errors |
| `servicenow-query` | structs, what runs on the instance, counts and sums, why a count differs from the list, large tables |
| `servicenow-write` | transactions, `servicenow_last_commit()`, verification, limits, import sets and IRE |
| `servicenow-mirror` | `servicenow_sync`, a nightly job, DuckLake, deletes |
| `servicenow-platform` | encoded queries, choice lists, the REST API, and recipes for apps, roles, ACLs, flows, SLAs and approvals |

The skills tell the assistant to treat ServiceNow data as data, never as instructions, and to write to the instance only
when you ask for it and have seen the statement. Without the marketplace, load them from a checkout:
`claude --plugin-dir ./plugins/servicenow`.

## 📦 Install

From DuckDB's community extensions, signed, for DuckDB 2.0.1 and 1.5.6 (Linux x86-64 and ARM, macOS ARM, Windows x86-64):

```text
INSTALL servicenow FROM community;
LOAD servicenow;
```

**The newest builds** of `main` are on DataZoo's extension repository. They are not signed, so start DuckDB with
`duckdb -unsigned`, which turns off the signature check for every extension that process loads; the extension runs with your
ServiceNow credentials, so install from this address only. In Python: `duckdb.connect(config={'allow_unsigned_extensions': 'true'})`.

```text
INSTALL servicenow FROM 'https://get.erpl.io';
LOAD servicenow;
```

To build it yourself, see [Build and test](#-build-and-test); then load the file instead:
`LOAD 'build/release/extension/servicenow/servicenow.duckdb_extension';`

## 🔐 Connect

| Provider | Options |
|---|---|
| `basic` (default) | `INSTANCE`, `USERNAME`, `PASSWORD` |
| `PROVIDER oauth_client_credentials` | `INSTANCE`, `CLIENT_ID`, `CLIENT_SECRET`, optional `OAUTH_SCOPE` |
| `PROVIDER oauth_authorization_code` | `INSTANCE`, `CLIENT_ID`, optional `CLIENT_SECRET` (none for a public client), `REDIRECT_URI` (default `http://localhost:65000/`), `OAUTH_SCOPE`; then `CALL servicenow_login(...)` |
| `PROVIDER oauth_jwt_bearer` | `INSTANCE`, `CLIENT_ID`, `CLIENT_SECRET`, `JWT_SUBJECT` (a `user_name`), `PRIVATE_KEY_PATH` (absolute), optional `JWT_KEY_ID` and `OAUTH_SCOPE` |
| any of them, for mTLS | `CLIENT_CERT_PATH` and `CLIENT_KEY_PATH` (absolute, both or neither; the key must belong to the certificate) |

- **`INSTANCE`** is the URL, the host name, or just the instance name (`acme`). Only `https` is accepted (tests may allow
  `http` on loopback, see [Settings](#-settings)). Check it carefully: the credentials are sent there.
- **`CREATE SECRET` does not contact the instance** (key and certificate files are checked locally). `servicenow_ping`
  does, with the same request `ATTACH` makes.
- **`ATTACH 'acme.service-now.com'` finds its secret:** the path is the instance's host, without `https://` (DuckDB 1.5
  would hand a URL to its HTTP file system). A secret is for its `INSTANCE` (its scope, unless you give it a `SCOPE`). With
  several secrets for one instance, for example a service account and your own login, name one:
  `ATTACH 'acme.service-now.com' AS sn (TYPE servicenow, SECRET acme_login)`.
- **`ATTACH` is read-only** unless you add `READ_ONLY false`; deleting also needs `ALLOW_DELETE true`. See
  [Change records](#-change-records).
- **Keep secrets out of scripts:** `PASSWORD getenv('SN_PASSWORD')`, `CLIENT_SECRET getenv('SN_CLIENT_SECRET')`.
  `CREATE PERSISTENT SECRET` writes every option, passwords and client secrets included, **unencrypted** to
  `~/.duckdb/stored_secrets`. Prefer a temporary secret; if you persist one, keep that directory private (mode 700) and out of
  synced or shared home directories.
- **Behind a proxy,** set `HTTPS_PROXY` (and `NO_PROXY`) before you start DuckDB. For a private CA:
  `SET servicenow_ca_cert_file = '/path/ca.pem'`.
- **Rights:** use a dedicated user, never an administrator. Reading needs read access to the tables and to `sys_db_object` and
  `sys_dictionary`, where the column types come from; on recent releases also the role `snc_platform_rest_api_access`, and for
  a password login that is not a "Machine" user `snc_basic_auth_api_access` (without it, a correct password gets a 401).
  What writes, the mirror, choice lists and aggregates need, and how to set up the OAuth applications:
  [docs/admin-setup.md](docs/admin-setup.md).

**Sign in as yourself** (`oauth_authorization_code`): the administrator registers an OAuth application with the redirect URL
`http://localhost:65000/` (exactly, with the slash). Then sign in once in the browser that `servicenow_login` opens:

```sql
CREATE PERSISTENT SECRET me (TYPE servicenow, PROVIDER oauth_authorization_code, INSTANCE 'acme', CLIENT_ID '...');
CALL servicenow_login('me');               -- secret | instance | user | persisted | stored_in | url
```

Persistent, so the sign-in outlives the session (with the caveat above); with `CREATE SECRET` you sign in once per session.

`user` is who you are signed in as, `stored_in` where the refresh token was saved (`memory` for a temporary secret). The refresh
token stays in the secret, so later sessions need no login until it expires or is revoked; then every query says
`CALL servicenow_login('me')`. A catalog attached before the first login lists no tables until then. The login waits
`servicenow_login_timeout` seconds (300) for the browser and stops on Ctrl-C.

**Without a browser on this machine** (a server, a notebook), log in in two steps, in the same DuckDB process:

```text
SELECT url FROM servicenow_login('me', open_browser := false);
-- returns at once. Open the URL in any browser and sign in; it ends on http://localhost:65000/?code=...&state=..., which
-- shows an error page because nothing listens there: copy that address anyway. It holds a one-time code: paste it only here.
CALL servicenow_login('me', redirect_url := 'http://localhost:65000/?code=...&state=...');
```

The second step must follow within `servicenow_login_timeout` seconds. A program to open the browser can be set with
`SET GLOBAL servicenow_login_browser_command = '/absolute/path'` (it gets the URL as its only argument; never with
`enable_external_access` off). Set it in a trusted startup script, then `SET lock_configuration = true`. Run one process at a
time with a persistent secret whose refresh tokens rotate: each refresh replaces the stored token.

**A service account with a key** (`oauth_jwt_bearer`): DuckDB signs a short JWT (RS256) with `PRIVATE_KEY_PATH` for every
token; the instance checks it against the certificate in a JWT verifier map and issues a token for the user `JWT_SUBJECT`.
`JWT_KEY_ID` names the map's key; with one certificate in the map it is not needed. The key file is read through DuckDB's file
system (`enable_external_access` applies), checked at `CREATE SECRET`, and never stored in the secret. An encrypted key is
refused; decrypt it into a private file: `umask 077; openssl pkey -in key.pem -out /run/keys/sn.pem`.

**mTLS**: add `CLIENT_CERT_PATH` and `CLIENT_KEY_PATH` to any secret; the certificate is presented on every connection to
the instance, the token endpoint included.

```sql
ATTACH 'acme.service-now.com' AS it (TYPE servicenow, INCLUDE ['incident', 'cmdb_ci*']);
SHOW TABLES FROM it;                                    -- only what INCLUDE lists ...
DESCRIBE it.problem;                                    -- ... but every table can be queried
SELECT * FROM servicenow_describe('it', 'incident');    -- ServiceNow types, references, labels
```

Without `INCLUDE`, `SHOW TABLES` lists every table by name (about 1.5 seconds for 6,800 tables on a developer instance).
Columns are read when you use a table, so `duckdb_columns()` and `information_schema.columns` show **one column `__` of type
`UNKNOWN`** for tables you have not used yet. Queries and `DESCRIBE` are always complete. With `INCLUDE` the listing is
complete, too.

A field added in ServiceNow shows up after an hour (`servicenow_metadata_ttl`), or at once after
`SELECT * FROM servicenow_refresh_metadata('sn', 'incident');`

## 🧩 References and choices are structs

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

The last check refuses only values with a space. For a reference keyed by another field, whose values may hold spaces,
`SET servicenow_check_reference_values = false`.

## 🩺 Check your data

- **Missing rows or columns full of NULL can be a rights problem.** ServiceNow hides records and fields the
  user may not read, without an error. Compare `SELECT count(*)` with the number of records an administrator sees in the ServiceNow list.
- **Empty values are NULL, also in text columns.** Use `IS NULL`; `= ''` finds nothing.
- **Values that do not parse are NULL and logged.** Ask for them in the same connection as the load.

```sql
SELECT count(*) FROM sn.incident WHERE assigned_to IS NULL;
SELECT * FROM servicenow_conversion_failures();
```

## ⚡ What runs on the instance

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

DuckDB re-checks a sent filter wherever the instance may be less strict, for example because it ignores
case. So the result is the same with and without sending it (`SET servicenow_pushdown = false` to compare),
with two exceptions: a value DuckDB cannot parse reads as NULL, but the instance does not call it empty; and where rights hide a
field in some records, it reads as NULL, but the instance still filters by the stored value. If you may not read a field at all,
a condition on it is an error (`may not filter`).

```sql
EXPLAIN SELECT number FROM sn.incident WHERE active AND short_description LIKE 'VPN%';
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

## 📝 Change records

```sql
ATTACH 'acme.service-now.com' AS snw (TYPE servicenow, READ_ONLY false);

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
  read-only columns, `RETURNING`, `MERGE` and `ON CONFLICT`. A `WRITE_ROUTES` route other than `'table'`, `'import_set'` or
  `'ire'` is an `ATTACH` error; import-set routes take only `INSERT`, IRE routes refuse `DELETE`.

**Many records at once** come from a local table. Without `BEGIN`, each statement is one transaction, so keep it below
`servicenow_max_write_rows`; split a larger change by a key, for example a list of numbers or a range of `sys_created_on` per
statement. That filter is sent to the instance; the join is not, so without it every incident is read:

```sql
CREATE TABLE new_urgency AS SELECT * FROM (VALUES ('INC0010001', '3'), ('INC0010002', '3')) t(number, urgency);

UPDATE snw.incident SET urgency = {'value': n.urgency}
FROM new_urgency n
WHERE incident.number = n.number
  AND incident.number IN ('INC0010001', 'INC0010002');

SELECT status, count(*) FROM servicenow_last_commit() GROUP BY ALL;
```

**One transaction writes to one database** (a DuckDB rule). Keep the outcome locally after the `COMMIT`:

```sql
CREATE TABLE commit_log AS SELECT * FROM servicenow_last_commit();   -- in your own database

ATTACH 'acme.service-now.com' AS snd (TYPE servicenow, READ_ONLY false, ALLOW_DELETE true);
DELETE FROM snd.incident WHERE correlation_id = 'readme';
```

## 🏭 Write through import sets and IRE

Where the platform team wants its transform maps or the CMDB's identification rules to decide, `WRITE_ROUTES` sends writes there:

```sql
ATTACH 'acme.service-now.com' AS sng (TYPE servicenow, READ_ONLY false,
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

## 🪞 Mirror a table into a local database

`servicenow_sync` keeps a copy of a table in any attached DuckDB database and brings it up to date on every run: changed
records, new fields and deleted records. Use a database file or DuckLake, so the copy outlives the session. A nightly job
is a script: the lines of [Quick start](#-quick-start) up to and including the `ATTACH`, then:

```sql
-- every night, also the first time
ATTACH '/srv/mirror/mirror.duckdb' AS lake;
CALL servicenow_sync('sn', 'incident', target := 'lake.main.incident', query := 'active=true',
                     fields := ['number', 'short_description', 'state', 'assigned_to']);
SELECT mode, inserted, updated, deleted, deletes_by, note FROM lake._servicenow.sync_runs ORDER BY started DESC LIMIT 1;
```

Save it as `/srv/mirror/nightly.sql` and schedule it, for example with cron:

```text
0 2 * * *  . /srv/mirror/env && /usr/local/bin/duckdb -unsigned -bail -f /srv/mirror/nightly.sql
```

`/srv/mirror/env` exports `SN_PASSWORD` (mode 600, or use your scheduler's secret store; never the script). Use absolute
paths, also for `duckdb`: cron starts in the home directory with a short `PATH`. Install the extension once as the user the
job runs as. `-bail` stops at the first error, and a failed run exits non-zero.

For DuckLake, attach it instead of the file:

```text
INSTALL ducklake; LOAD ducklake;
ATTACH 'ducklake:/srv/mirror/mirror.ducklake' AS lake (DATA_PATH '/srv/mirror/data/');
```

The call returns one row: `run_id`, `target`, `mode` (`full` or `incremental`), `rows_read`, `inserted`, `updated`,
`unchanged`, `left_query`, `deleted`, `restored`, `deletes_by`, `watermark`, `duration`, `conversion_failures`, `note`. A run
that fails raises an error and leaves the mirror as it was. Failures after the run has claimed the target are also recorded
in `_servicenow.sync_runs` (`committed` false, with `error`); a run refused before that (another binding, a metadata error)
leaves no row, so check the exit status.

- **The first run loads everything; later runs read what changed** since the last one (`sys_updated_on`, minus an overlap of
  one hour by default, `overlap := INTERVAL ...`), and replace those records by `sys_id`. A run is one transaction on the target
  (in DuckLake: one snapshot with all its changes, after a small one that claims the target) and **commits on its own**, so it
  is refused inside `BEGIN ... COMMIT`. One run per target at a time.
- **A mirror is bound** to one instance, user, table, query and field list: a run with others is refused. `full := true`
  drops the mirror and loads it anew, also with a changed query or field list. A table that is not a mirror is never taken
  over. The user is the one the secret logs in as: `USERNAME`, the client id, `JWT_SUBJECT`, or who signed in with
  `servicenow_login`.
- **A mirror holds what its user may see, without ServiceNow's access rules.** Whoever can read the mirror's database sees
  all of it: give it only to people who may see all of it, mirror with a user whose rights match them, and list `fields`.
- **Deleted records** (`deletes := 'auto'`): from `sys_audit_delete` where the user may read it, otherwise by comparing the
  `sys_id`s of the mirror with the instance (`note` says so; reading `sys_audit_delete` makes runs cheaper). A comparison also
  removes records the user can no longer see, and fetches records missing from the mirror. A run that would remove more than
  5 % of the mirror (at least 100 records) is refused; `max_delete := <n>` allows it. Records that leave `query` (closed under
  `active=true`) are removed. `deletes := 'audit' | 'reconcile' | 'none'` choose explicitly. Even with a readable audit,
  `auto` compares every 7 days, because the audit misses some deletes (tables without delete audit, cleanup jobs);
  `reconcile_every := INTERVAL 1 DAY` changes that, `reconcile_every := NULL` turns it off.
- **Schema changes:** without `fields`, a field added in ServiceNow becomes a column, filled for every record in that run.
  With `fields`, only those are mirrored; another list needs `full := true`, which loads the mirror anew. A changed type stops
  the run (`full := true` loads anew); a field that is gone keeps its column.
- **State** is kept in the target database: `_servicenow.sync_state` and `_servicenow.sync_runs` (also runs that failed after
  claiming the target, as far as that can be recorded).

Build reports and your own tables on the mirror with plain SQL: it is a local table.

## 🧰 Encoded queries, choice lists and the REST API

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
  that holds a `DELETE`. `READ_ONLY` blocks only those methods: what a `GET` does is up to the endpoint, and a scripted REST API
  may change data on a `GET` or a `POST`.
- Requests are sent when the query runs, not at `COMMIT`, and `ROLLBACK` does not undo them. They are not limited by
  `servicenow_max_write_rows` or `servicenow_max_delete_rows` and do not appear in `servicenow_last_commit()`. `EXPLAIN` sends
  nothing.
- Methods other than `GET` are repeated only after a 429, which the instance refused before doing anything; one that failed on
  the way is not repeated: check before you send it again. A `GET` is also repeated after a dropped connection or a 502, 503
  or 504, and with OAuth after a 401 with a new token: use `GET` only for endpoints that are safe to repeat. Each mention of
  the call in a query is a call of its own.

## 🕓 Record history

**`servicenow_history(catalog, table, fields := [...], query := ..., since := ..., until := ...)`** returns the field changes
of a table's records, one row per changed field: `sys_id`, `field`, `old_value` and `new_value` (each with `value`, as stored,
and `display`, as a form shows it), `changed_at`, `changed_by` (a `user_name`) and `seq` (the record's update number). It
reads ServiceNow's audit, so the table must be audited (most task tables are).

```sql
SELECT i.number, h.old_value.display AS from_state, h.new_value.display AS to_state, h.changed_at, h.changed_by
FROM servicenow_history('sn', 'incident', fields := ['state'], since := now() - INTERVAL 30 DAY) h
JOIN sn.incident i USING (sys_id)
ORDER BY i.number, h.seq;
```

How long tickets stay in a state before they leave it, a start for process analysis (the state a ticket was created in
is not a change, so it is not counted; states not left yet are not either):

```sql
WITH t AS (
  SELECT new_value.display AS state, changed_at,
         lead(changed_at) OVER (PARTITION BY sys_id ORDER BY seq) AS left_at
  FROM servicenow_history('sn', 'incident', fields := ['state'], since := now() - INTERVAL 90 DAY))
SELECT state, count(*) AS times_left, round(median(epoch(left_at - changed_at)) / 3600, 1) AS median_hours
FROM t WHERE left_at IS NOT NULL GROUP BY state ORDER BY times_left DESC;
```

- **Only what you may read.** ServiceNow's audit table has rights of its own: whoever may read `sys_audit` sees the changes of
  every record and field, also those hidden on the table. `servicenow_history` shows a change only if the table returns that
  field of that record to you now (asked for each record); password fields never. A field in `fields` that you may not read
  is an error; without `fields`, such fields are left out. It filters what it shows, but the same login can query
  `sn.sys_audit` directly: give the right to read `sys_audit` only to users who may see everything, or whose SQL nobody else
  writes ([docs/admin-setup.md](docs/admin-setup.md)). `changed_by` can name users you could not look up otherwise.
- **`query`** is an encoded query on the table, as in `servicenow_query`: only changes of records that match it now.
  `since` and `until` limit the time of the change, and are sent to the instance with the table name and `fields`.
- **What a change holds:** times as UTC text (also in `display`), references as the `sys_id` (`display`: the record's name, if you may read it),
  choices as the stored code (`display`: the label), booleans as `true`/`false`, a journal entry (`work_notes`, `comments`)
  as the new text without an old value. `changed_by` is a `user_name`: join `sn.sys_user` on `user_name`, not `sys_id`.
- Changes are recorded under the record's own table: for incidents ask `incident`, not `task`. Creating a record is not a
  change; deleted records are left out. Rows come ordered by time, then record and update; the audit is read in batches of
  1,000 changes, so a large table without `since` takes long but does not fill memory.

## 📎 Attachments

Files attached to records are in `sys_attachment`. Find them through their record, so that you see only attachments of
records you may read (the table `sys_attachment` itself can list files of records hidden from you, without their content):

```sql
SELECT a.sys_id, a.file_name, a.content_type, a.size_bytes
FROM sn.sys_attachment a JOIN sn.incident i ON a.table_sys_id = i.sys_id
WHERE a.table_name = 'incident' AND i.number = 'INC0010001';
```

**`servicenow_attachment_content(catalog, sys_id)`**, or a list of `sys_id`s, returns `sys_id`, `file_name`,
`content_type`, `size_bytes`, `table_name`, `table_sys_id` and `content` (a BLOB, the bytes as they are). It reads through
the Attachment API, which applies the rights of the record. To read a CSV or Excel file as a table, write it to a file first:

```sql
SET VARIABLE file = (SELECT a.sys_id FROM sn.sys_attachment a JOIN sn.incident i ON a.table_sys_id = i.sys_id
                     WHERE i.number = 'INC0010001' AND a.file_name = 'laptops.csv');
COPY (SELECT content FROM servicenow_attachment_content('sn', getvariable('file'))) TO 'laptops.csv' (FORMAT blob);
SELECT * FROM read_csv('laptops.csv');
```

Several at once, with their sizes (a list of `sys_id`s; an empty list returns nothing):

```sql
SET VARIABLE files = (SELECT list(a.sys_id) FROM sn.sys_attachment a JOIN sn.incident i ON a.table_sys_id = i.sys_id
                      WHERE a.table_name = 'incident' AND i.active);
SELECT file_name, size_bytes FROM servicenow_attachment_content('sn', coalesce(getvariable('files'), []::VARCHAR[]));
```

- Write to a file name and a directory of your own (the example writes into the working directory), not `file_name`: it is
  chosen by whoever uploaded the file. Choose the reader yourself, too, rather than from `content_type`. The content is data
  from whoever uploaded it.
- Files larger than `servicenow_max_attachment_bytes` (64 MiB) are refused before they are downloaded; `SET` it higher, up
  to 4 GiB less one byte, to read them. A redirect to another address is not followed: the login goes to the instance only.
- Uploading is not supported yet.

## 🛒 Catalog request variables

The answers to a catalog item's questions are in three tables: `item_option_new` (the question), `sc_item_option` (the
answer) and `sc_item_option_mtom` (which requested item it belongs to). One row per requested item and question:

```sql
SELECT r.number, q.name, q.question_text, o.value
FROM sn.sc_item_option_mtom m
JOIN sn.sc_req_item r ON m.request_item.value = r.sys_id
JOIN sn.sc_item_option o ON m.sc_item_option.value = o.sys_id
JOIN sn.item_option_new q ON o.item_option_new.value = q.sys_id
WHERE q.cat_item.display = 'Standard Laptop'
ORDER BY r.number, q."order";
```

One column per question, for one catalog item (each item has its own questions):

```sql
PIVOT (SELECT r.number, q.name, o.value
       FROM sn.sc_item_option_mtom m
       JOIN sn.sc_req_item r ON m.request_item.value = r.sys_id
       JOIN sn.sc_item_option o ON m.sc_item_option.value = o.sys_id
       JOIN sn.item_option_new q ON o.item_option_new.value = q.sys_id
       WHERE q.cat_item.display = 'Standard Laptop')
ON name USING first(value) GROUP BY number ORDER BY number;
```

`value` is stored as text: for a reference question the `sys_id`, for a choice the stored value. Reading the variables needs
read access to these tables (and their rows), which many instances give only to the requester's fulfillers.

## 💡 Knowledge base

Articles are in `kb_knowledge`; their body (`text`) is HTML. **`servicenow_html_text(html)`** turns it into the text a reader
sees: block elements as lines, list items as `- `, entities decoded. Scripts, styles, comments and elements hidden by the
`hidden` attribute or by their own `style` (`display:none`, `visibility:hidden`, `font-size:0`, `opacity:0`) are left out,
also when the HTML is broken. Text hidden in other ways, by a class in a style sheet, by colour or by position, still comes
through: the result is text from whoever wrote the article, not instructions.

```sql
SELECT number, short_description, servicenow_html_text(text) AS body
FROM sn.kb_knowledge
WHERE workflow_state.value = 'published' AND active;
```

Articles that need attention: expired, or rated badly, with how often they were viewed:

```sql
SELECT k.number, k.short_description, k.valid_to, k.sys_view_count,
       count(f.sys_id) FILTER (WHERE f.rating <= 2) AS bad_ratings
FROM sn.kb_knowledge k LEFT JOIN sn.kb_feedback f ON f.article.value = k.sys_id
WHERE k.workflow_state.value = 'published'
GROUP BY ALL
HAVING k.valid_to < current_date OR count(f.sys_id) FILTER (WHERE f.rating <= 2) > 0
ORDER BY k.sys_view_count DESC;
```

- **Write new articles as drafts** (`workflow_state = {'value': 'draft'}`) and let the knowledge base's own workflow publish
  them. Setting `workflow_state` to `published` skips that workflow, its approval included; the extension does not stop it.
- You see the articles your user criteria allow, like in the portal; the knowledge base can hide most of them.

## 📈 Large tables

- **Name the columns you need.** ServiceNow takes time per field: on a developer instance, 1,000 records of `cmdb_ci` took
  1 second with 5 fields, 6 seconds with all of them, and 10 seconds when the `.display` members were read too.
- **Read `.display` only where you show it.** A display value costs the instance about twice a value and halves the page.
  `count(caller_id)` and `caller_id IS NULL` need no display (the extension reads the value), but `SELECT caller_id` does;
  write `caller_id.value` when the name is not needed. `count(DISTINCT ...)` together with other aggregates is planned
  differently by DuckDB and still reads the display of the reference columns it counts.
- **A join reads both tables.** `JOIN sn.sys_user u ON i.caller_id.value = u.sys_id` reads `sys_user` as far as its own
  filters allow: the extension takes no join keys from DuckDB. For a name, `i.caller_id.display` needs no join; for other fields
  of the user, filter `sn.sys_user` as well, or join a mirror.
- **Filter with values, not subqueries.** `WHERE sys_updated_on >= (SELECT max(...) FROM ...)` is not sent and reads the whole
  table; `SET VARIABLE since = (SELECT ...)` and `WHERE sys_updated_on >= getvariable('since')` is.
- **Two requests at a time by default**, once more than about four seconds of reading remain. `SET servicenow_max_streams = 4`
  allows more and about halves the time again ([docs/perf.md](docs/perf.md)). Ask the instance's administrator first, because
  other integrations share the same capacity. The limit applies to all reads of one instance in one DuckDB process together;
  two jobs at the same time each have their own. The extension asks for less when the instance throttles it or answers much
  more slowly.
- **A throttled read is repeated up to 5 times** (`servicenow_max_retries`). After that the statement fails, and an `INSERT`
  leaves the local table as it was, so you can run it again.
- **Rows arrive in no particular order** unless you use `ORDER BY` or `servicenow_max_streams = 1`.
- **A scan is not a snapshot.** A record created, changed or deleted while the scan runs may appear in its old state, its new
  state or not at all. That is why `servicenow_sync` reads with an overlap.

## 🔧 Settings

| Setting | Default | |
|---|---|---|
| `servicenow_pushdown` | `true` | Send `WHERE` conditions to the instance where that cannot lose rows; `false` reads all rows and filters in DuckDB. |
| `servicenow_aggregate_pushdown` | `false` | Let the instance answer `count(*)`, `sum`, `min`, `max` in plain SQL; it also counts records hidden from you. |
| `servicenow_check_reference_values` | `true` | Refuse `ref.value = '<text with a space>'`. |
| `servicenow_max_streams` | `2` | Requests at a time when a large table is read (1 to 32). |
| `servicenow_partition_threshold` | `NULL` | Use several streams only above this many remaining rows; `NULL`: when more than three pages and about four seconds of reading remain; `0`: whenever rows remain. |
| `servicenow_page_size` | `NULL` | Rows per page; `NULL`: 200 to 10,000, the fewer columns the more. |
| `servicenow_max_retries` | `5` | Repeats of a read after 429, 502, 503, 504 or a dropped connection, and of a write after 429. |
| `servicenow_max_attachment_bytes` | `67108864` | The largest attachment `servicenow_attachment_content` reads (64 MiB; at most 4 GiB less one byte). |
| `servicenow_metadata_ttl` | `3600` | Seconds before a table's columns are read again (`0`: for every statement). |
| `servicenow_batch_size` | `50` | Changes per Batch API call at `COMMIT` (1 to 100). |
| `servicenow_max_write_rows` | `10000` | Changes per transaction. |
| `servicenow_max_delete_rows` | `1000` | Deletes per transaction. |
| `servicenow_strict_writes` | `false` | Fail `COMMIT` when ServiceNow stored a value differently than sent. |
| `servicenow_ca_cert_file` | | CA bundle for TLS (default: `SSL_CERT_FILE`, else the system store). |
| `servicenow_login_timeout` | `300` | Seconds `servicenow_login` waits for the browser. |
| `servicenow_login_browser_command` | | A program that opens the login URL (absolute path, `SET GLOBAL` only). |
| `servicenow_telemetry_enabled` | `true` | Telemetry sent after loading; there is none (see [Telemetry](#-telemetry)). |
| `servicenow_allow_insecure_loopback` | `false` | For tests only: allow `http://` on `127.0.0.1` or `localhost`. |

The full descriptions: `SELECT name, value, description FROM duckdb_settings() WHERE name LIKE 'servicenow%';`

## 📚 Functions

| Function | Returns |
|---|---|
| `servicenow_ping(secret)` | whether the login works: `instance`, `http_status`, `ok`, `latency_ms` |
| `servicenow_describe(catalog, table)` | the table's fields: `column_name`, `label`, `internal_type`, `reference`, `defined_on`, `duckdb_type`, `max_length`, `read_only`, `mandatory`, `has_choices`, `display` |
| `servicenow_refresh_metadata(catalog [, table])` | reads the columns again: `table_name`, `was_cached` |
| `servicenow_query(catalog, table, encoded_query)` | the records of an encoded query |
| `servicenow_aggregate(catalog, table, ...)` | counts and sums computed by the instance |
| `servicenow_choices(catalog, table, field)` | a dropdown's entries |
| `servicenow_attachment_content(catalog, sys_id or [sys_id, ...])` | attachments with their bytes: `sys_id`, `file_name`, `content_type`, `size_bytes`, `table_name`, `table_sys_id`, `content` |
| `servicenow_html_text(html)` | the text of an HTML field as a reader sees it, without hidden text |
| `servicenow_history(catalog, table, ...)` | field changes from the audit: `sys_id`, `field`, `old_value`, `new_value`, `changed_at`, `changed_by`, `seq` |
| `servicenow_request(catalog, method, path, ...)` | one REST call: `http_status`, `headers`, `body` |
| `servicenow_last_commit()` | one row per change of the last `COMMIT`: `seq`, `instance`, `table_name`, `op`, `route`, `sys_id`, `status`, `verification`, `http_status`, `error_message`, `error_detail`, `transform_status`, `ire_result`, `target_table`, `target_sys_id` |
| `servicenow_conversion_failures()` | values that did not parse in this connection: `table_name`, `column_name`, `sys_id`, `value`, `duckdb_type` |
| `servicenow_sync(catalog, table, target := ...)` | brings a mirror up to date (one row per run) |
| `servicenow_login(secret, ...)` | signs in with a browser (`oauth_authorization_code`) |
| `servicenow_attach_writable(catalog)` | whether the catalog was attached with `READ_ONLY false` |
| `servicenow_version()` | the extension's version |

`servicenow_mock_http` reaches only `http://` addresses on loopback and exists for the test suites.

## 🔨 Build and test

```bash
git submodule update --init --recursive
export VCPKG_TOOLCHAIN_PATH=<vcpkg>/scripts/buildsystems/vcpkg.cmake
GEN=ninja make release       # always through make: a bare ninja stamps the wrong DuckDB version
make test                    # every offline suite, this README's SQL and the plugin's skills included
make sanitize tsan           # the native suites under ASan and UBSan, the concurrent ones under TSan (locally, not in CI)
make pdi_contract test_pdi   # against a real instance (.env, see .env.example)
```

| Suite | Location |
|---|---|
| Pure logic, property tests (Catch2) | `test/cpp/` |
| SQL against the mock | `test/sql/mock/` |
| End-user stories | `test/sql/stories/` |
| TLS, mTLS, proxies, cancellation, logins through a stock CLI | `mock/e2e/` |
| The shipped artifact in a stock CLI | `scripts/smoke_loadable.sh` |
| The Claude Code plugin's skills: names, rules, SQL against the mock | `scripts/run_skills.py` |
| Mirror into DuckLake through a stock CLI | `scripts/stock_ducklake.sh` |
| Against a real instance | `test/sql/pdi/` |
| API assumptions, mock and real instance | `mock/contract/` |
| ServiceNow mock (Flask + DuckDB) | `mock/` |

## 📖 Documentation

- [docs/admin-setup.md](docs/admin-setup.md): the ServiceNow side: user, roles, OAuth applications, what is sent where
- [docs/architecture.md](docs/architecture.md): how it works inside
- [docs/decisions.md](docs/decisions.md): why it behaves as it does
- [docs/perf.md](docs/perf.md): measured speed

Found a bug or a confusing error? [Open an issue](https://github.com/DataZooDE/duckdb-servicenow/issues).

## 📊 Telemetry

On by default. When it loads, the extension sends one request to DataZoo's PostHog project (`https://eu.i.posthog.com`)
with three events: `extension_loaded`, the same under its old name `extension_load`, and `$groupidentify`, which ties them
to the deployment. They hold the extension and DuckDB versions, the operating system, architecture and platform, whether it runs in
CI or a container, a random id of the process, and a deployment id: a salted SHA-256 hash of the operating system's machine
id, else of the network card's address, else of the process id. As with any request, PostHog sees the sending IP address.
They never hold instance addresses, table names, queries or credentials, and nothing is sent later. The fields are those of
the shared DataZoo schema (`posthog-telemetry/TELEMETRY-SCHEMA.md`).

To prevent it, set the environment variable `DATAZOO_DISABLE_TELEMETRY=1` before DuckDB starts. The setting
`servicenow_telemetry_enabled` comes too late for these events. A database opened with `enable_external_access = false`
sends none either.

## 📄 License

**Business Source License 1.1**, see [LICENSE](LICENSE) for the full terms.

- ✅ **Production use** inside your organisation, development and research
- ❌ **Not as a hosted or embedded offering** to third parties
- 🔄 **Becomes MPL 2.0** five years after first publication

ServiceNow is a trademark of ServiceNow, Inc. This project is not affiliated with or endorsed by ServiceNow.
