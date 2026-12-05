#!/usr/bin/env bash
# What a user does: load the shipped .duckdb_extension into a stock DuckDB CLI of the same version and
# query the mock. Everything else tests a binary with the extension linked in, which proves neither the
# version stamp nor the symbol resolution at LOAD time.
# Usage: scripts/smoke_loadable.sh [build_dir]
set -euo pipefail
cd "$(dirname "$0")/.."
BUILD="${1:-build/release}"
EXT="$PWD/$BUILD/extension/servicenow/servicenow.duckdb_extension"
VERSION="$(git -C duckdb describe --tags --exact-match HEAD)"
[ -f "$EXT" ] || { echo "FAIL: $EXT is not built"; exit 1; }
CLI="$(scripts/stock_duckdb.sh "$VERSION")"
export CLI EXT DATAZOO_DISABLE_TELEMETRY=1
scripts/with_mock.sh bash -euo pipefail -c '
run() { "$CLI" -unsigned -noheader -list -bail -c "$1" 2>&1; }
PRE="LOAD '"'"'$EXT'"'"';
SET servicenow_allow_insecure_loopback = true;
CREATE SECRET sn (TYPE servicenow, INSTANCE '"'"'$SERVICENOW_MOCK_URL'"'"', USERNAME '"'"'admin'"'"', PASSWORD '"'"'mockpass'"'"');
ATTACH '"'"''"'"' AS sn (TYPE servicenow, SECRET sn);"
check() { # check <name> <sql> <expected last line>
	out="$(run "$PRE $2")" || { echo "FAIL: $1"; echo "$out"; exit 1; }
	got="$(echo "$out" | tail -1)"
	[ "$got" = "$3" ] || { echo "FAIL: $1: expected \"$3\", got:"; echo "$out"; exit 1; }
	echo "ok: $1"
}
check "filtered count" "SELECT count(*) > 0 FROM sn.incident WHERE active AND priority.value = '"'"'1'"'"';" true
check "join of two ServiceNow tables" "SELECT count(*) = (SELECT count(*) FROM sn.incident) FROM sn.incident i JOIN sn.sys_user u ON i.caller_id.value = u.sys_id;" true
scripts/stock_ducklake.sh
check "display values" "SELECT display FROM (SELECT DISTINCT priority.display FROM sn.incident WHERE priority.value = '"'"'1'"'"');" "1 - Critical"
'
echo "smoke_loadable: $VERSION ok"
