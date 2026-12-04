#!/usr/bin/env bash
# The README's SQL blocks in a stock CLI against the mock. Usage: scripts/run_readme_tests.sh [build_dir]
set -euo pipefail
cd "$(dirname "$0")/.."
export EXT="$PWD/${1:-build/release}/extension/servicenow/servicenow.duckdb_extension"
CLI="$(scripts/stock_duckdb.sh "$(git -C duckdb describe --tags --exact-match HEAD)")"
export CLI
exec scripts/with_mock.sh python3 scripts/run_readme.py
