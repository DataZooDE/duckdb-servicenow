#!/usr/bin/env bash
# Run a command with SERVICENOW_PDI_* from .env (existing environment variables win).
# The file is read literally, not sourced: a password may contain $, quotes or backslashes.
# Values are never printed.
# Usage: scripts/with_pdi_env.sh [--check] command args...
set -euo pipefail
ENV_FILE="${SERVICENOW_ENV_FILE:-$(cd "$(dirname "$0")/.." && pwd)/.env}"
if [ -f "$ENV_FILE" ]; then
	while IFS= read -r line || [ -n "$line" ]; do
		line="${line%$'\r'}"
		line="${line#export }"
		case "$line" in SERVICENOW_PDI_URL=* | SERVICENOW_PDI_USER=* | SERVICENOW_PDI_PASSWORD=* | SERVICENOW_PDI_OAUTH_CLIENT_ID=* | SERVICENOW_PDI_JWT_CLIENT_ID=* | SERVICENOW_PDI_JWT_KEY=* | SERVICENOW_PDI_JWT_CLIENT_SECRET=* | SERVICENOW_PDI_JWT_KEY_PEM=* | SERVICENOW_PDI_ADMIN_USER=* | SERVICENOW_PDI_ADMIN_PASSWORD=*) ;; *) continue ;; esac
		key="${line%%=*}"
		value="${line#*=}"
		case "$value" in
		\"*\") value="${value#\"}" value="${value%\"}" ;;
		\'*\') value="${value#\'}" value="${value%\'}" ;;
		esac
		[ -n "${!key:-}" ] || export "$key=$value"
	done <"$ENV_FILE"
fi
missing=""
for v in SERVICENOW_PDI_URL SERVICENOW_PDI_USER SERVICENOW_PDI_PASSWORD; do
	[ -n "${!v:-}" ] || missing="$missing $v"
done
if [ -n "$missing" ]; then
	echo "PDI credentials are not set:$missing. Fill in $ENV_FILE (see .env.example)." >&2
	exit 2
fi
if ! [[ "$SERVICENOW_PDI_URL" =~ ^(https?://)?[A-Za-z0-9.-]+(:[0-9]+)?/?$ ]]; then
	echo "SERVICENOW_PDI_URL must be the host only, for example https://devNNNNN.service-now.com: no path, query, login or stray quote (a pasted login link could put the password into logs)." >&2
	exit 2
fi
[ "${1:-}" = "--check" ] && { echo "PDI credentials are set"; exit 0; }
exec "$@"
