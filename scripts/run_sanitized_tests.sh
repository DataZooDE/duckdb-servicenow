#!/usr/bin/env bash
# Catch2, offline SQL, mock SQL and story suites of a sanitizer build. Any report fails the run.
# Usage: scripts/run_sanitized_tests.sh [build_dir]
set -euo pipefail
cd "$(dirname "$0")/.."
BUILD="${1:-build/sanitize}"
export ASAN_OPTIONS="halt_on_error=1:abort_on_error=0:detect_leaks=1:detect_stack_use_after_return=1"
export UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1"
export DATAZOO_DISABLE_TELEMETRY=1
SN_FUZZ_ROUNDS="${SN_FUZZ_ROUNDS:-1}" "$BUILD/test/servicenow_unit_tests"
scripts/unittest_no_skips.sh "$BUILD" "test/sql/servicenow*"
scripts/run_mock_sql_tests.sh "$BUILD"
scripts/run_story_tests.sh "$BUILD"
echo "sanitizers: no findings"
