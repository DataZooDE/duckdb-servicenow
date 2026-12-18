#!/usr/bin/env bash
# Run steps of the shipment non-conformity example in one local DuckDB file (ncr.duckdb).
# Usage: examples/shipment-ncr/run.sh 01 02 ...   (no argument: all steps, 09 = the dashboard's data; "cleanup" removes the ServiceNow records)
#
# Environment (never on the command line):
#   SAP_PASSWORD                     SAP user's password; SAP_USER (DEVELOPER), SAP_ASHOST (localhost), SAP_SYSNR (00),
#                                    SAP_CLIENT (001), SAP_ODATA_URL (http://localhost:50000/sap/opu/odata/sap)
#   SERVICENOW_URL, SERVICENOW_USER, SERVICENOW_PASSWORD   the instance; or SERVICENOW_PDI_* from scripts/with_pdi_env.sh
#   NCR_TAG                          correlation_id of every record the example writes (duckdb-sn-test:shipment-ncr)
#   NWRFC_LIB                        directory of the SAP NW RFC SDK libraries (erpl's RFC needs them)
#   DUCKDB                           DuckDB 2.0 CLI (duckdb)
set -euo pipefail
cd "$(dirname "$0")"

export SAP_USER="${SAP_USER:-DEVELOPER}" SAP_ASHOST="${SAP_ASHOST:-localhost}" SAP_SYSNR="${SAP_SYSNR:-00}"
export SAP_CLIENT="${SAP_CLIENT:-001}" SAP_ODATA_URL="${SAP_ODATA_URL:-http://localhost:50000/sap/opu/odata/sap}"
export SERVICENOW_URL="${SERVICENOW_URL:-${SERVICENOW_PDI_URL:-}}" SERVICENOW_USER="${SERVICENOW_USER:-${SERVICENOW_PDI_USER:-}}"
export SERVICENOW_PASSWORD="${SERVICENOW_PASSWORD:-${SERVICENOW_PDI_PASSWORD:-}}"
export NCR_TAG="${NCR_TAG:-duckdb-sn-test:shipment-ncr}"
[ -n "${NWRFC_LIB:-}" ] && export LD_LIBRARY_PATH="$NWRFC_LIB${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
DUCKDB="${DUCKDB:-duckdb}"

steps=("$@")
[ ${#steps[@]} -eq 0 ] && steps=(01 02 03 04 05 06 07 08 09 verify)
for s in "${steps[@]}"; do
	f=$(ls ${s}*.sql 2>/dev/null | head -1)
	[ -n "$f" ] || { echo "no step $s" >&2; exit 1; }
	echo "== $f"
	if [ "$s" = 09 ]; then   # the dashboard's data: local tables only, no SAP, no ServiceNow
		mkdir -p dashboard/data && "$DUCKDB" -no-agent -bail ncr.duckdb -c ".read $f"; continue
	fi
	: "${SAP_PASSWORD:?set SAP_PASSWORD in the environment}"
	# -unsigned: erpl comes from get.erpl.io, not from DuckDB's community repository
	"$DUCKDB" -no-agent -unsigned -bail ncr.duckdb -c ".read 00_connect.sql" -c ".read $f"
done
