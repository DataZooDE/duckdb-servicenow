#!/usr/bin/env bash
# Log the PDI's admin in through a real (headless) browser, so the instance is not reclaimed.
# ServiceNow reclaims a PDI after 10 days without an explicit login to the instance; REST calls by the
# integration user do not count. Whether an automated login counts is ServiceNow's call (docs/decisions.md).
# Reads SERVICENOW_PDI_URL, SERVICENOW_PDI_ADMIN_USER and SERVICENOW_PDI_ADMIN_PASSWORD (environment or .env).
# Prints no credential. Needs uvx (uv) and Chrome. Exit 0: logged in; otherwise the reason on stderr.
set -euo pipefail
if [ -z "${SN_PDI_READY:-}" ]; then
	SN_PDI_READY=1 exec "$(dirname "$0")/with_pdi_env.sh" "$0" "$@"
fi
for v in SERVICENOW_PDI_ADMIN_USER SERVICENOW_PDI_ADMIN_PASSWORD; do
	[ -n "${!v:-}" ] || { echo "$v is not set (.env or environment)." >&2; exit 2; }
done
url="${SERVICENOW_PDI_URL%/}"
case "$url" in *://*) ;; *) url="https://$url" ;; esac

export RODNEY_HOME; RODNEY_HOME="$(mktemp -d)"
rodney() { uvx --quiet rodney "$@"; }
cleanup() { rodney stop >/dev/null 2>&1 || true; sleep 1; rm -rf "$RODNEY_HOME" 2>/dev/null || true; }
trap cleanup EXIT

rodney start >/dev/null
rodney open "$url/login.do" >/dev/null
rodney waitload >/dev/null
if ! rodney exists '#user_password' >/dev/null; then
	# a hibernating PDI shows a wake-up page; only the developer site wakes it
	echo "No login form at the instance (title: $(rodney title)). Hibernating? Wake it on developer.servicenow.com." >&2
	exit 1
fi
rodney input '#user_name' "$SERVICENOW_PDI_ADMIN_USER" >/dev/null
rodney input '#user_password' "$SERVICENOW_PDI_ADMIN_PASSWORD" >/dev/null
rodney click '#sysverb_login' >/dev/null
# Logged in: the session knows the user. The login redirects several times, so poll instead of waitload.
who=""
for _ in $(seq 30); do
	sleep 2
	who="$(rodney js 'fetch("/api/now/ui/user/current_user",{headers:{Accept:"application/json","X-UserToken":(window.g_ck||"")}}).then(r=>r.ok?r.json():{}).then(j=>(j.result&&j.result.user_name)||"")' 2>/dev/null || true)"
	[ -n "$who" ] && break
	rodney exists '#user_password' >/dev/null 2>&1 && rodney exists '.outputmsg_error, .notification-error' >/dev/null 2>&1 && break
done
if [ "$who" != "$SERVICENOW_PDI_ADMIN_USER" ]; then
	echo "Login failed: still on '$(rodney title)' ($(rodney url | sed 's#^https://[^/]*##'))." >&2
	exit 1
fi
echo "Logged in to the PDI as the admin user at $(date -u +'%F %T') UTC."
