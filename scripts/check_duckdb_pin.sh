#!/usr/bin/env bash
# The duckdb submodule, scripts/duckdb_version.env and the workflow must name the same release: DuckDB's
# C++ API differs between versions, so a drifted submodule makes every local green meaningless.
set -euo pipefail
cd "$(dirname "$0")/.."
. scripts/duckdb_version.env
have="$(git ls-tree HEAD duckdb | awk '{print $3}')"
fail=0
[ "$have" = "$DUCKDB_SHA" ] || { echo "FAIL: the duckdb submodule is at $have, scripts/duckdb_version.env says $DUCKDB_SHA ($DUCKDB_TAG)"; fail=1; }
grep -q "duckdb_version: $DUCKDB_TAG\$" .github/workflows/MainDistributionPipeline.yml ||
	{ echo "FAIL: MainDistributionPipeline.yml does not build $DUCKDB_TAG"; fail=1; }
[ "$fail" = 0 ] && echo "OK: duckdb pinned at $DUCKDB_TAG"
exit "$fail"
