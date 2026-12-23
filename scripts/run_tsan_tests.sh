#!/usr/bin/env bash
# Parallel scans, metadata races and the connection pool under ThreadSanitizer. Any report fails the run.
# Usage: scripts/run_tsan_tests.sh [build_dir]
set -euo pipefail
cd "$(dirname "$0")/.."
BUILD="${1:-build/tsan}"
SUPP="$PWD/scripts/tsan_suppressions.txt"
export TSAN_OPTIONS="halt_on_error=1:second_deadlock_stack=1:suppressions=$SUPP"
export DATAZOO_DISABLE_TELEMETRY=1
for t in parallel page_size metadata_robust request_budget limit topn display_filters aggregate_pushdown servicenow_query write_concurrent write_outcomes sync_basic sync_concurrent write_governed auth_code auth_code_faults auth_jwt; do
	# These two start a browser command with fork(). DuckDB's jemalloc then takes all its locks, more than the 128 that TSan's
	# deadlock detector can count: it aborts, and hangs while it prints why. Races are still found.
	case "$t" in auth_code | auth_code_faults) options="$TSAN_OPTIONS:detect_deadlocks=0" ;; *) options="$TSAN_OPTIONS" ;; esac
	TSAN_OPTIONS="$options" scripts/run_mock_sql_tests.sh "$BUILD" "test/sql/mock/$t.test"
done
echo "thread sanitizer: no findings"
