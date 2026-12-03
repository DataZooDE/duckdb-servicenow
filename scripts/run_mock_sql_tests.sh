#!/usr/bin/env bash
# Start the ServiceNow mock on a free loopback port, run the mock sqllogictests, stop it.
# Usage: scripts/run_mock_sql_tests.sh [build_dir] [test_glob]
set -euo pipefail
cd "$(dirname "$0")/.."
BUILD="${1:-build/release}"
GLOB="${2:-test/sql/mock/*}"
PORT="$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])')"
LOG="$(mktemp)"
(cd mock && exec uv run --locked python -m mock_servicenow --port "$PORT") >"$LOG" 2>&1 &
MOCK_PID=$!
trap 'kill "$MOCK_PID" 2>/dev/null || true; rm -f "$LOG"' EXIT
for _ in $(seq 1 100); do
  if curl --noproxy "*" -sf -X POST "http://127.0.0.1:$PORT/__mock/reset" >/dev/null 2>&1; then break; fi
  sleep 0.2
done
curl --noproxy "*" -sf -X POST "http://127.0.0.1:$PORT/__mock/reset" >/dev/null || { cat "$LOG"; echo "mock did not start"; exit 1; }
export SERVICENOW_MOCK_URL="http://127.0.0.1:$PORT"
"$BUILD/test/unittest" "$GLOB"
