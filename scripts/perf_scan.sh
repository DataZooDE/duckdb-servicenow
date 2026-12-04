#!/usr/bin/env bash
# Scan throughput against the mock with injected latency, through the shipped artifact in a stock CLI.
# Usage: [ROWS=1000000] [DELAY_MS=200] [PAGE=1000|NULL] [SETTINGS="SET servicenow_max_streams = 4;"] scripts/perf_scan.sh [build_dir]
# The mock renders pages on one core, so the latency must dominate for stream counts to show.
set -euo pipefail
cd "$(dirname "$0")/.."
export ROWS="${ROWS:-1000000}" DELAY_MS="${DELAY_MS:-200}" PAGE="${PAGE:-1000}" SETTINGS="${SETTINGS:-}"
export EXT="$PWD/${1:-build/release}/extension/servicenow/servicenow.duckdb_extension" DATAZOO_DISABLE_TELEMETRY=1
CLI="$(scripts/stock_duckdb.sh "$(git -C duckdb describe --tags --exact-match HEAD)")"
export CLI
exec scripts/with_mock.sh python3 - <<'PY'
import json, os, resource, subprocess, time, urllib.request
env = os.environ
mock, rows = env["SERVICENOW_MOCK_URL"], int(env["ROWS"])
opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
def post(path, body):
    req = urllib.request.Request(mock + path, json.dumps(body).encode(), {"Content-Type": "application/json"})
    opener.open(req, timeout=600).read()
post("/__mock/synthetic", {"name": "u_synth_perf", "rows": rows})
post("/__mock/faults", [{"path": "/api/now/table/u_synth_perf", "delay_ms": int(env["DELAY_MS"]), "times": 10**9}])
pre = f"""LOAD '{env['EXT']}'; SET servicenow_allow_insecure_loopback = true;
CREATE SECRET sn (TYPE servicenow, INSTANCE '{mock}', USERNAME 'admin', PASSWORD 'mockpass');
ATTACH '' AS sn (TYPE servicenow, SECRET sn); DESCRIBE sn.u_synth_perf; SET servicenow_page_size = {env['PAGE']}; {env['SETTINGS']}
"""
def run(sql):
    t0 = time.monotonic()
    r = subprocess.run([env["CLI"], "-unsigned", "-noheader", "-list", "-bail", "-c", pre + sql], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    return time.monotonic() - t0, r.stdout.strip().splitlines()[-1]
setup, _ = run("SELECT 1;")
took, out = run("SELECT count(*) || ' ' || count(DISTINCT sys_id) || ' ' || sum(hash(u_name, u_value, u_amount, u_flag, u_ts) % 1000003) FROM sn.u_synth_perf;")
n, distinct, checksum = out.split()
assert int(n) == int(distinct) == rows, f"expected {rows} distinct rows, got {out}"
took -= setup
print(f"rows={rows} page={env['PAGE']} delay_ms={env['DELAY_MS']} settings='{env['SETTINGS']}' "
      f"seconds={took:.1f} rows_per_s={rows / took:.0f} peak_mb={resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss // 1024} checksum={checksum}")
PY
