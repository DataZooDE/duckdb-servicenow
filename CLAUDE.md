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
- Never write instance credentials into files, commands, commits, test output or replies.
- PDI credentials live only in the gitignored `.env` (template: `.env.example`), read by scripts as
  `SERVICENOW_PDI_URL`, `SERVICENOW_PDI_USER`, `SERVICENOW_PDI_PASSWORD`. Never print or `cat` it.
- `scripts/check_no_credentials.sh` must be clean before every commit.
- PDI tests touch only records they created (`correlation_id = 'duckdb-sn-test:<run-id>'`).

## Definition of done
- Work outside-in: the end-user SQL story in `test/sql/stories/` is the first red test. Stories read
  like a user's session (secret, ATTACH, explore, query, write, read back) with realistic data.
- A phase is done when its stories pass on both DuckDB lines, through the loadable extension in a
  stock CLI, **and against the PDI**. Without PDI credentials it is "mock-verified, PDI open".
- Every error a user can trigger in a story is asserted with its full text. README examples run as
  tests.
- Any bug found by the PDI, a sanitizer, fuzzing or a review gets a red test first.
- Sanitizers (`make sanitize`, `make tsan`) run locally at every phase end. In CI only one nightly job checks for memory errors
  and leaks (ASan, LeakSanitizer, UBSan); nothing per push, no ThreadSanitizer: CI minutes cost money (the user, 2026-12-05).

## Crew reviews
- `agent-crew` (review mode) before Phases 6, 7 and 9 (design) and at each phase end (code quality,
  security); a UX round (SQL surface, error messages, docs) at the end of the test-hardening work
  and of Phases 8 and 9.
- Run it in a separate git worktree without `.env`; never put PDI output into a brief.
- Verify each finding against the code. Record decisions and rejected findings in
  `docs/decisions.md`. No open critical or high finding at phase end.
