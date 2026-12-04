#!/usr/bin/env bash
# Mock SQL tests share one mock and run in random order: each must reset it before its first ATTACH.
set -euo pipefail
cd "$(dirname "$0")/.."
fail=0
for f in test/sql/mock/*.test; do
	reset="$(grep -n '__mock/reset' "$f" | head -1 | cut -d: -f1 || true)"
	attach="$(grep -nE '^ATTACH ' "$f" | head -1 | cut -d: -f1 || true)"
	if [ -z "$reset" ] || { [ -n "$attach" ] && [ "$reset" -gt "$attach" ]; }; then
		echo "FAIL: $f does not reset the mock before it attaches"
		fail=1
	fi
done
[ "$fail" = 0 ] && echo "OK: every mock test starts from a reset mock"
exit "$fail"
