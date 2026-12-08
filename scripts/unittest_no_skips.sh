#!/usr/bin/env bash
# Run DuckDB's unittest and fail when a test was skipped: a missing extension or variable is not a pass.
# Usage: scripts/unittest_no_skips.sh <build_dir> <test_glob>
set -euo pipefail
OUT="$(mktemp)"
EMPTY="$(mktemp -d)" # as on a CI runner: extensions installed in ~/.duckdb must not stand in for a missing "require"
trap 'rm -rf "$OUT" "$EMPTY"' EXIT
HOME="$EMPTY" "$1/test/unittest" "$2" 2>&1 | grep -v "^Replacing deprecated" | tee "$OUT"
if grep -qE "[1-9][0-9]* skipped test|^Skipped tests|No tests ran|were skipped|total skipped [1-9]" "$OUT"; then
	echo "FAIL: tests were skipped or none matched $2"
	exit 1
fi
