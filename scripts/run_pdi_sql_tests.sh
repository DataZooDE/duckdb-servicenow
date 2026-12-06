#!/usr/bin/env bash
# The SQL suite and the user stories against a real instance. Credentials: .env (scripts/with_pdi_env.sh).
# Usage: scripts/run_pdi_sql_tests.sh [build_dir]
set -euo pipefail
cd "$(dirname "$0")/.."
if [ -z "${SN_PDI_READY:-}" ]; then
	SN_PDI_READY=1 exec scripts/with_pdi_env.sh "$0" "$@"
fi
BUILD="${1:-build/release}"
case "$SERVICENOW_PDI_URL" in *://*) ;; *) SERVICENOW_PDI_URL="https://$SERVICENOW_PDI_URL" ;; esac
export SERVICENOW_PDI_URL="${SERVICENOW_PDI_URL%/}" DATAZOO_DISABLE_TELEMETRY=1
export SERVICENOW_STORY_URL="$SERVICENOW_PDI_URL" SERVICENOW_STORY_USER="$SERVICENOW_PDI_USER"
export SERVICENOW_STORY_PASSWORD="$SERVICENOW_PDI_PASSWORD"
# JWT (test/sql/pdi/auth_jwt.test): the key as a file (.env: SERVICENOW_PDI_JWT_KEY) or as text (CI secret
# SERVICENOW_PDI_JWT_KEY_PEM). Without the JWT application's id and secret that one test is left out, and said so.
jwt=1
if [ -z "${SERVICENOW_PDI_JWT_KEY:-}" ] && [ -n "${SERVICENOW_PDI_JWT_KEY_PEM:-}" ]; then
	key_dir="$(mktemp -d)"
	trap 'rm -rf "$key_dir"' EXIT
	(umask 077 && printf '%s\n' "$SERVICENOW_PDI_JWT_KEY_PEM" > "$key_dir/jwt.key")
	export SERVICENOW_PDI_JWT_KEY="$key_dir/jwt.key"
fi
if [ -z "${SERVICENOW_PDI_JWT_CLIENT_ID:-}" ] || [ -z "${SERVICENOW_PDI_JWT_CLIENT_SECRET:-}" ] || [ -z "${SERVICENOW_PDI_JWT_KEY:-}" ]; then
	echo "JWT bearer not configured (SERVICENOW_PDI_JWT_CLIENT_ID, _CLIENT_SECRET, _KEY or _KEY_PEM): test/sql/pdi/auth_jwt.test left out"
	jwt=0
fi
rc=0
if [ "$jwt" = 1 ]; then
	globs=("test/sql/pdi/*")
else # DuckDB's test runner takes no exclusions: the files one by one
	globs=()
	for f in test/sql/pdi/*.test; do
		[ "$(basename "$f")" = auth_jwt.test ] || globs+=("$f")
	done
fi
for glob in "${globs[@]}" "test/sql/stories/*"; do
	scripts/unittest_no_skips.sh "$BUILD" "$glob" 2>&1 | python3 scripts/redact.py || rc=1
done
exit "$rc"
