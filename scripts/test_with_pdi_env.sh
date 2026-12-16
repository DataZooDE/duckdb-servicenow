#!/usr/bin/env bash
# Self-test of with_pdi_env.sh with throwaway values.
set -euo pipefail
RUN="$(cd "$(dirname "$0")" && pwd)/with_pdi_env.sh"
TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT
export SERVICENOW_ENV_FILE="$TMP/env"
unset SERVICENOW_PDI_URL SERVICENOW_PDI_USER SERVICENOW_PDI_PASSWORD SERVICENOW_PDI_ADMIN_USER SERVICENOW_PDI_ADMIN_PASSWORD
check() { [ "$2" = "$3" ] && echo "ok: $1" || { echo "FAIL: $1"; exit 1; }; }
rc=0; "$RUN" true 2>"$TMP/err" || rc=$?; check "missing file fails" "$rc" 2
cat >"$SERVICENOW_ENV_FILE" <<'X'
# comment
SERVICENOW_PDI_URL=https://example.service-now.com
export SERVICENOW_PDI_USER="svc"
SERVICENOW_PDI_PASSWORD=a$b"c'd\e=f #g
SERVICENOW_PDI_ADMIN_USER=admin
SERVICENOW_PDI_ADMIN_PASSWORD='p w'
IGNORED=1
X
check "special characters survive" "$("$RUN" printenv SERVICENOW_PDI_PASSWORD)" "a\$b\"c'd\\e=f #g"
check "quotes are stripped" "$("$RUN" printenv SERVICENOW_PDI_USER)" "svc"
check "the admin login is read (pdi_keepalive.sh)" "$("$RUN" sh -c 'echo "$SERVICENOW_PDI_ADMIN_USER/$SERVICENOW_PDI_ADMIN_PASSWORD"')" "admin/p w"
check "other variables are ignored" "$("$RUN" sh -c 'echo "${IGNORED:-none}"')" "none"
check "the environment wins" "$(SERVICENOW_PDI_USER=other "$RUN" printenv SERVICENOW_PDI_USER)" "other"
rc=0; SERVICENOW_PDI_URL='https://example.service-now.com/login.do?user_name=a&user_password=hunter2' "$RUN" true 2>"$TMP/err" || rc=$?
check "a login link is refused" "$rc" 2
check "without showing it" "$(grep -c 'hunter2\|login.do?' "$TMP/err" || true)" 0
check "a trailing slash is fine" "$(SERVICENOW_PDI_URL=https://example.service-now.com/ "$RUN" echo ok)" ok
rc=0; SERVICENOW_PDI_URL='"https://example.service-now.com' "$RUN" true 2>"$TMP/err" || rc=$?
check "a stray quote is refused" "$rc" 2
