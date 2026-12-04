#!/usr/bin/env bash
# Self-test of check_no_credentials.sh: it must reject each planted problem and accept a clean tree.
set -euo pipefail
CHECK="$(cd "$(dirname "$0")" && pwd)/check_no_credentials.sh"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
git -C "$TMP" init -q
run() { (cd "$TMP" && git add -fA . && "$CHECK" "$TMP") >"$TMP.out" 2>&1; }
expect() { # expect <pass|fail> <name>
	local got=pass
	run || got=fail
	if [ "$got" != "$1" ]; then
		echo "FAIL: $2: expected $1, got $got"; cat "$TMP.out"; rm -f "$TMP.out"; exit 1
	fi
	echo "ok: $2"
}
printf 'SERVICENOW_PDI_URL=\nSERVICENOW_PDI_USER=\nSERVICENOW_PDI_PASSWORD=\n' >"$TMP/.env.example"
expect pass "empty example file"
echo 'SERVICENOW_PDI_PASSWORD=x' >"$TMP/.env"; expect fail ".env is tracked"; rm "$TMP/.env"
echo 'SERVICENOW_PDI_PASSWORD=x' >"$TMP/.env.example"; expect fail "example file has a value"
printf 'SERVICENOW_PDI_PASSWORD=\n' >"$TMP/.env.example"
echo "-- https://dev""98765.service-now.com" >"$TMP/a.test"; expect fail "a real PDI host is tracked"; rm "$TMP/a.test"
echo 'Authorization: Basic '"$(printf 'svc_duckdb:%s' longpassword | base64)" >"$TMP/a.json"
expect fail "a Basic header is tracked"; rm "$TMP/a.json"
echo "-- https://dev12345.service-now.com" >"$TMP/a.test"; expect pass "the placeholder host is allowed"
expect pass "clean again"
rm -f "$TMP.out"
