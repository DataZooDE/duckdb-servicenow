# duckdb-servicenow — working rules

## Process: strict red → green TDD
1. Write the test first (Catch2 for pure code in `src/pure`, pytest for mock fidelity in
   `mock/tests`, sqllogictest under `test/sql/mock` for anything ServiceNow-facing).
2. Run it and confirm it fails **for the intended reason**, not because something else is broken.
3. Write the smallest code that passes; run the slice's suite and the fast suites.
4. Commit test and implementation together. Record the red failure in the commit body as
   `red: <first failing line>`. `main` stays green.

## Conventions
- Conventional commits (`feat:`, `fix:`, `test:`, `chore:`, `docs:`, `refactor:`). No AI attribution
  lines in commits or PRs (ERPL family convention).
- Python tooling uses `uv` only (`uv sync`, `uv run`). No pip, no requirements.txt.
- Pure logic lives in `src/pure` and must not include DuckDB headers, so Catch2 tests build fast.
- Never name a secret option `SCOPE` (clashes with DuckDB's secret scope). Use `OAUTH_SCOPE`.
- `DUCKDB_VERSION` comes from the duckdb submodule tag (`git describe --tags --exact-match`);
  never hard-code it (2.0 version-stamp pitfall).
- C++ tests that open a DuckDB instance set `allocator_background_threads=true`.
- sqllogictest `require-env` skips only when the variable is unset.

## Mock
- `mock/` is a wire-compatible ServiceNow mock (Flask + DuckDB). Every behaviour that encodes an
  HLD assumption carries `@pytest.mark.assumption("A-x")` and is checked against a PDI.
- Strict mode (default; header `X-Mock-Strict: false` disables) returns 400 for unknown fields or
  operators in `sysparm_query`. A real instance drops them silently, which would hide pushdown bugs.
- Control endpoints: `POST /__mock/reset`, `GET|DELETE /__mock/requests`.

## Secrets
- Never write instance credentials into files, commands, commits or test output. PDI tests use a
  dummy Basic secret; the network proxy injects the real credential.
