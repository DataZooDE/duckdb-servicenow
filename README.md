# duckdb-servicenow

A DuckDB extension that attaches a ServiceNow instance as a SQL catalog: every table your user may read
becomes a SQL table, and filters run on the instance where possible.

**Status:** reads only. Tested on DuckDB 2.0.1 and 1.5.6 against a mock ServiceNow, and on 2.0.1 against a
real instance (a developer instance). `INSERT`, `UPDATE` and `DELETE` are in development.

## Load it

There is no published build yet. Build it (see [below](#build-and-test)), start a DuckDB CLI of the same
version with `duckdb -unsigned`, and load the file:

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

- **`INSTANCE`** is the URL, the host name, or just the instance name (`acme`).
- **`CREATE SECRET` does not check the login.** `servicenow_ping` does, with the same request `ATTACH` makes.
- **Rights the user needs:** read access to the tables you query, and to `sys_db_object` and `sys_dictionary`, where the
  column types come from; on recent releases also the roles `snc_platform_rest_api_access` (Table API) and, for a
  password login that is not a "Machine" user, `snc_basic_auth_api_access`. Without the latter, a correct password gets a 401.

```sql
SELECT * FROM servicenow_ping('acme_login');

ATTACH '' AS it (TYPE servicenow, SECRET acme_login, INCLUDE ['incident', 'cmdb_ci*']);
SHOW TABLES FROM it;                                    -- only what INCLUDE lists ...
DESCRIBE it.problem;                                    -- ... but every table can be queried
SELECT * FROM servicenow_describe('it', 'incident');    -- ServiceNow types, references, labels
```

Without `INCLUDE`, `SHOW TABLES` lists every table by name (about 3 seconds for 6,700 tables). Columns are read when you
use a table, so `duckdb_columns()` and `information_schema.columns` show **one column `__` of type `UNKNOWN`** for tables
you have not used yet. Queries and `DESCRIBE` are always complete. With `INCLUDE` the listing is complete, too.

A field added in ServiceNow shows up after an hour, or at once with `servicenow_refresh_metadata('sn', 'incident')`.

## References and choices are structs

| Member | Reference (`caller_id`) | Choice (`priority`) |
|---|---|---|
| `value` | the `sys_id` | the stored code, **as text**: `'1'` |
| `display` | the name shown in ServiceNow | the label: `1 - Critical` |
| `link` | REST link to the record | `NULL` |

In list fields (`watch_list`) each member is an array. Currency fields have the members `amount` and `currency`.

```sql
SELECT count(*) FROM sn.incident WHERE priority.value IN ('1', '2');       -- runs on the instance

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

## What runs on the instance

`EXPLAIN` shows the encoded query each scan sends; `none (reads the whole table)` means every row is
transferred and filtered in DuckDB.

| Sent to the instance | Filtered in DuckDB |
|---|---|
| `=`, `IN`, `BETWEEN` and ranges on numbers and times | casts and functions: `priority.value::INTEGER <= 2` |
| `active`, `NOT active` | anything on `.display` |
| `=`, `IN`, `LIKE 'x%'`, `LIKE '%x%'` on text | `<>`, `<`, `>` on text; ranges and `LIKE` on `.value` |
| `=`, `IN` on `.value` | durations, joins, `count(*)`, `ORDER BY ... LIMIT` |
| `IS NULL` | |

DuckDB re-checks a sent filter wherever the instance may be less strict, for example because it ignores
case. So the result is the same with and without sending it (`SET servicenow_pushdown = false` to compare),
with one exception: a value DuckDB cannot parse reads as NULL, but the instance does not call it empty.

```sql
EXPLAIN SELECT number FROM sn.incident WHERE active AND short_description LIKE 'VPN%';
```

## Large tables and nightly loads

- **Name the columns you need.** ServiceNow takes time per field. On a developer instance, 1,000 records of `cmdb_ci` took
  1 second with 5 fields, 6 seconds with all of them and 10 seconds with the display values too.
- **Two requests at a time by default**, once more than about four seconds of reading remain. `SET servicenow_max_streams = 4`
  was almost twice as fast again: 134,000 records with 5 fields in 229 s (1), 116 s (2) and 62 s (4). Ask the instance's
  administrator first, because other integrations share the same capacity. The extension slows down when the instance
  throttles it or answers much more slowly.
- **Rows arrive in no particular order** unless you use `ORDER BY` or `servicenow_max_streams = 1`.
- **A scan is not a snapshot.** A record created or deleted while the scan runs may be in the result or not.

Load everything once, then only what changed. Put the date in a variable first: with a subquery in the filter, the whole
table is read.

```sql
CREATE TABLE incidents (sys_id VARCHAR PRIMARY KEY, number VARCHAR, title VARCHAR, sys_updated_on TIMESTAMPTZ);
INSERT INTO incidents SELECT sys_id, number, short_description, sys_updated_on FROM sn.incident;

SET VARIABLE since = (SELECT max(sys_updated_on) FROM incidents);      -- the next night
INSERT OR REPLACE INTO incidents
SELECT sys_id, number, short_description, sys_updated_on FROM sn.incident
WHERE sys_updated_on >= getvariable('since');

DELETE FROM incidents WHERE sys_id NOT IN (SELECT sys_id FROM sn.incident);   -- deleted in ServiceNow, or hidden from you
```

## Check your data

- **Missing rows or columns full of NULL can be a rights problem.** ServiceNow hides records and fields the
  user may not read, without an error. Check the user's roles before you trust a count.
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
make sanitize tsan           # the native suites under ASan and UBSan, the concurrent ones under TSan
make pdi_contract test_pdi   # against a real instance (.env, see .env.example)
```

| Suite | Location |
|---|---|
| Pure logic, property tests (Catch2) | `test/cpp/` |
| SQL against the mock | `test/sql/mock/` |
| End-user stories | `test/sql/stories/` |
| TLS, proxies, cancellation through a stock CLI | `mock/e2e/` |
| API assumptions, mock and real instance | `mock/contract/` |
| ServiceNow mock (Flask + DuckDB) | `mock/` |

## License

Business Source License 1.1, see [LICENSE](LICENSE).
