#!/usr/bin/env bash
# Run the mock sqllogictests against a fresh mock.
# Usage: scripts/run_mock_sql_tests.sh [build_dir] [test_glob]
set -euo pipefail
cd "$(dirname "$0")/.."
exec scripts/with_mock.sh scripts/unittest_no_skips.sh "${1:-build/release}" "${2:-test/sql/mock/*}"
