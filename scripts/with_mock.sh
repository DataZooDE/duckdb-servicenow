#!/usr/bin/env bash
# Start the ServiceNow mock on a free loopback port, run a command with SERVICENOW_MOCK_URL set, stop it.
# Usage: scripts/with_mock.sh command args...
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PORT="$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])')"
LOG="$(mktemp)"
KEYS="$(mktemp -d)"
(cd "$ROOT/mock" && exec uv run --locked python -m mock_servicenow --port "$PORT") >"$LOG" 2>&1 &
MOCK_PID=$!
trap 'kill "$MOCK_PID" 2>/dev/null || true; rm -f "$LOG"; rm -rf "$KEYS"' EXIT
for _ in $(seq 1 100); do
	if curl --noproxy "*" -sf -X POST "http://127.0.0.1:$PORT/__mock/reset" >/dev/null 2>&1; then break; fi
	sleep 0.2
done
curl --noproxy "*" -sf -X POST "http://127.0.0.1:$PORT/__mock/reset" >/dev/null || { cat "$LOG"; echo "mock did not start"; exit 1; }
export SERVICENOW_MOCK_URL="http://127.0.0.1:$PORT" SERVICENOW_MOCK_HOST="127.0.0.1:$PORT"
# The same mock under another name. Throttling is remembered per instance URL and process, so a test that counts streams must
# not share the URL with tests that provoke a 429.
export SERVICENOW_MOCK_URL2="http://localhost:$PORT"
# Throwaway RSA keys for JWT bearer tests, made for this run (no key is ever committed): two, to test a wrong one.
for k in jwt other; do
	openssl genpkey -quiet -algorithm RSA -pkeyopt rsa_keygen_bits:2048 -out "$KEYS/$k.key" 2>/dev/null
	openssl pkey -in "$KEYS/$k.key" -pubout -out "$KEYS/$k.pub"
done
openssl pkey -in "$KEYS/jwt.key" -aes256 -passout pass:x -out "$KEYS/encrypted.key"
export SERVICENOW_TEST_KEYS="$KEYS"
# the public key as a JSON string, to configure the mock from SQL
SERVICENOW_TEST_JWT_PUB_JSON="$(python3 -c 'import json,sys; print(json.dumps(open(sys.argv[1]).read()))' "$KEYS/jwt.pub")"
export SERVICENOW_TEST_JWT_PUB_JSON
# servicenow_login tests: a free port for the redirect listener, and stand-in browsers
SERVICENOW_TEST_LOGIN_PORT="$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])')"
export SERVICENOW_TEST_LOGIN_PORT
export SERVICENOW_TEST_BROWSER="$ROOT/scripts/test_browser.sh"
export SERVICENOW_TEST_BROWSER_TAMPER="$ROOT/scripts/test_browser_tamper.sh"
"$@"
