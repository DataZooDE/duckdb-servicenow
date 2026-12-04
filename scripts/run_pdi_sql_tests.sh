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
rc=0
for glob in "test/sql/pdi/*" "test/sql/stories/*"; do
	scripts/unittest_no_skips.sh "$BUILD" "$glob" 2>&1 | python3 scripts/redact.py || rc=1
done
exit "$rc"
