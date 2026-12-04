#!/usr/bin/env bash
# TLS, proxy, cancellation and sandbox tests through a stock DuckDB CLI. Usage: scripts/run_e2e_tests.sh [build_dir]
set -euo pipefail
cd "$(dirname "$0")/.."
export EXT="$PWD/${1:-build/release}/extension/servicenow/servicenow.duckdb_extension"
CLI="$(scripts/stock_duckdb.sh "$(git -C duckdb describe --tags --exact-match HEAD)")"
export CLI
cd mock && exec uv run --locked pytest -q e2e
