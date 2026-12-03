# duckdb-servicenow

A DuckDB extension that attaches a ServiceNow instance as a SQL catalog:

```sql
CREATE SECRET sn (TYPE servicenow, INSTANCE 'https://acme.service-now.com',
                  USERNAME 'svc_duckdb', PASSWORD '...');
ATTACH '' AS sn (TYPE servicenow, SECRET sn);
SELECT number, priority.display FROM sn.incident WHERE active AND priority.value <= 2;
UPDATE sn.incident SET state = 2 WHERE number = 'INC0010001';
```

Status: under construction (red/green TDD). Design: see the BRD/HLD in the research repo
(`2026-12-02-duckdb-servicenow-extension/`).

## Usage (current state)

```sql
CREATE SECRET sn (TYPE servicenow, INSTANCE 'https://acme.service-now.com',
                  USERNAME 'svc_duckdb', PASSWORD '...');
ATTACH '' AS sn (TYPE servicenow, SECRET sn, INCLUDE ['incident', 'cmdb_ci*']);

SELECT number, priority.display, caller_id.display
FROM sn.incident
WHERE active = true AND opened_at >= now() - INTERVAL 7 DAY;   -- pushed as an encoded query

DESCRIBE sn.incident;                                  -- dictionary types, inherited fields first
SELECT * FROM servicenow_describe('sn', 'incident');    -- internal type, reference, defined_on, ...
SELECT * FROM servicenow_conversion_failures();         -- wire values that did not parse
```

The ATTACH path may be empty: the secret names the instance. If given, it must match the
secret's instance. On DuckDB 1.5, DuckDB reserves `http://`/`https://` paths for httpfs, so
there give the host without a scheme (`'acme.service-now.com'`) or `''`.

Attached instances are read-only unless `READ_ONLY false` is given (BR-6); writes arrive in a
later phase.

## Build and test

```bash
make release                 # DuckDB v2.0.1 + extension
make unit_test               # Catch2, pure code
make mock_test               # pytest, ServiceNow mock fidelity
make test_mock               # sqllogictests against the mock
```

The mock (`mock/`, Flask + DuckDB, run with `uv`) speaks the Table, Aggregate, Batch and OAuth
APIs and exposes `/__mock/*` control endpoints for resets, request logs, business rules, ACLs,
fault injection and synthetic scale tables.

## License

Business Source License 1.1 — see [LICENSE](LICENSE).
