#!/usr/bin/env bash
# The Claude Code plugin's skills (plugins/servicenow) checked against the build, their SQL in a stock CLI against the mock.
# Usage: scripts/run_skills_tests.sh
set -euo pipefail
cd "$(dirname "$0")/.."
CLI="$(scripts/stock_duckdb.sh "$(git -C duckdb describe --tags --exact-match HEAD)")"
export CLI
python3 scripts/run_skills.py --self-test
exec scripts/with_mock.sh python3 scripts/run_skills.py
