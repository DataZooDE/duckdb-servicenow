#!/usr/bin/env bash
# Random-seed fuzzing of the filter pushdown and the pure parsers; run locally at phase ends (not in CI).
# Usage: scripts/run_fuzz.sh [build_dir]
set -euo pipefail
cd "$(dirname "$0")/.."
BUILD="${1:-build/release}"
SN_FUZZ_SEED=random SN_FUZZ_ROUNDS=20 "$BUILD/test/servicenow_unit_tests" "[property]"
trap 'rm -f test/sql/mock/nightly_fuzz*.test' EXIT
python3 scripts/gen_differential.py --fuzz-seed random --fuzz-cases 2000 --fuzz-out test/sql/mock/nightly_fuzz.test
scripts/run_mock_sql_tests.sh "$BUILD" "*nightly_fuzz*"
