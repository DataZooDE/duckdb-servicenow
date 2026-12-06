# Contract suite: the API assumptions of docs/assumptions.md, executable

The same tests run against the mock and a real instance (PDI):

    make mock_contract     # starts the mock
    make pdi_contract      # needs SERVICENOW_PDI_* (from .env)

- A test **fails** when the target breaks something the extension relies on.
- `observe(key, value)` records *how* the target behaves where several answers are acceptable.
  Observations go to `observed/<target>.json`: booleans, counts and formats only, never record
  data, host names or credentials.
- `observed/pdi.json` is the reference. With it present, `make mock_contract` also fails when the
  mock behaves differently from the PDI.
- Records are created on `incident` with `correlation_id = 'duckdb-sn-test:<run-id>'` and deleted at
  the end. Out-of-the-box records are only read. `scripts/pdi_sweep.py` removes leftovers.
