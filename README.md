# duckdb-servicenow

A DuckDB extension that attaches a ServiceNow instance as a SQL catalog. Every table your user may
read is a SQL table; filters run on the instance.

```sql
CREATE SECRET sn (TYPE servicenow, INSTANCE 'https://acme.service-now.com',
                  USERNAME 'svc_duckdb', PASSWORD '...');
ATTACH '' AS sn (TYPE servicenow, SECRET sn);

SELECT number, short_description, priority.display
FROM sn.incident
WHERE active AND priority.value IN ('1', '2')
ORDER BY number;
```

**Status:** reads work, on DuckDB 2.0.1 and 1.5.6. Writes (`INSERT`, `UPDATE`, `DELETE`) are in
development. Design: BRD and HLD in the research repo (`2026-12-02-duckdb-servicenow-extension/`).

## Explore

```sql
CREATE SECRET sn (TYPE servicenow, INSTANCE 'https://acme.service-now.com',
                  USERNAME 'svc_duckdb', PASSWORD '...');
SELECT * FROM servicenow_ping('sn');                    -- does the login work?

ATTACH '' AS sn (TYPE servicenow, SECRET sn, INCLUDE ['incident', 'cmdb_ci*']);
SHOW TABLES FROM sn;                                    -- only what INCLUDE lists ...
DESCRIBE sn.problem;                                    -- ... but every table can be queried
SELECT * FROM servicenow_describe('sn', 'incident');    -- ServiceNow types, references, labels
```

- **`INCLUDE`** limits the listing, not the access. Use it on large instances, where listing
  thousands of tables is slow.
- **The ATTACH path may be empty,** because the secret names the instance. If you give one, it must
  match. On DuckDB 1.5, write the host without a scheme (`'acme.service-now.com'`) or `''`.
- **The attached instance is read-only** unless you attach with `READ_ONLY false`.

## References and choices

Reference fields (`caller_id`) and choice fields (`priority`) are structs with three members:

| Member | Reference (`caller_id`) | Choice (`priority`) |
|---|---|---|
| `value` | the `sys_id` | the stored code, **as text**: `'1'`, not `1` |
| `display` | the name shown in ServiceNow | the label: `1 - Critical` |
| `link` | REST link to the record | `NULL` |

```sql
CREATE SECRET sn (TYPE servicenow, INSTANCE 'https://acme.service-now.com',
                  USERNAME 'svc_duckdb', PASSWORD '...');
ATTACH '' AS sn (TYPE servicenow, SECRET sn);

-- compare the stored code; cast it for a range
SELECT count(*) FROM sn.incident WHERE priority.value::INTEGER <= 2;

-- join on the sys_id
SELECT i.number, u.name, u.email
FROM sn.incident i JOIN sn.sys_user u ON i.caller_id.value = u.sys_id
WHERE i.opened_at >= now() - INTERVAL 7 DAY;
```

## What runs on the instance

`EXPLAIN` shows the encoded query each scan sends. A filter is sent only if the instance cannot lose
rows by applying it; DuckDB re-checks it wherever the two might disagree, for example because
ServiceNow compares text case-insensitively. Everything else is filtered in DuckDB, so results are the same with and
without pushdown (`SET servicenow_pushdown = false` to compare).

```sql
CREATE SECRET sn (TYPE servicenow, INSTANCE 'https://acme.service-now.com',
                  USERNAME 'svc_duckdb', PASSWORD '...');
ATTACH '' AS sn (TYPE servicenow, SECRET sn);

EXPLAIN SELECT number FROM sn.incident WHERE active AND short_description LIKE 'VPN%';
SELECT * FROM servicenow_conversion_failures();         -- values that did not parse (read as NULL)
```

## Build and test

```bash
export VCPKG_TOOLCHAIN_PATH=<vcpkg>/scripts/buildsystems/vcpkg.cmake
GEN=ninja make release       # always through make: a bare ninja stamps the wrong DuckDB version
make test                    # every offline suite: unit, SQL, mock, contract, stories, README
make smoke_loadable          # the shipped artifact in a stock DuckDB CLI
make pdi_contract            # the API assumptions against a real instance (.env, see .env.example)
```

| Suite | Location |
|---|---|
| Pure logic, property tests (Catch2) | `test/cpp/` |
| SQL against the mock | `test/sql/mock/` |
| End-user stories | `test/sql/stories/` |
| API assumptions, mock and real instance | `mock/contract/` |
| ServiceNow mock (Flask + DuckDB) | `mock/` |

## License

Business Source License 1.1, see [LICENSE](LICENSE).
