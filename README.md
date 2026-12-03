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
