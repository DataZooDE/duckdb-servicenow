#!/usr/bin/env bash
# Time what a user does first, against the real instance (read-only), through the shipped artifact in a stock CLI.
# The SQL goes through stdin, so credentials never show up in the process list.
# Usage: [LIMIT_S=240] [ONLY=text in a case] scripts/perf_pdi.sh [build_dir]
set -euo pipefail
cd "$(dirname "$0")/.."
export EXT="$PWD/${1:-build/release}/extension/servicenow/servicenow.duckdb_extension" DATAZOO_DISABLE_TELEMETRY=1
CLI="$(scripts/stock_duckdb.sh "$(git -C duckdb describe --tags --exact-match HEAD)")"
export CLI
scripts/with_pdi_env.sh python3 - <<'PY' 2>&1 | scripts/with_pdi_env.sh python3 scripts/redact.py
import os, subprocess, time
e, limit = os.environ, float(os.environ.get("LIMIT_S", "240"))
q = lambda s: s.replace("'", "''")
url = e["SERVICENOW_PDI_URL"].rstrip("/")
url = url if "://" in url else "https://" + url
pre = f"""LOAD '{e['EXT']}';
CREATE SECRET sn (TYPE servicenow, INSTANCE '{q(url)}', USERNAME '{q(e['SERVICENOW_PDI_USER'])}', PASSWORD '{q(e['SERVICENOW_PDI_PASSWORD'])}');
ATTACH '' AS sn (TYPE servicenow, SECRET sn);
"""
CASES = [
    ("attach", "SELECT 1;"),
    ("first query, count on incident", "SELECT count(*) FROM sn.incident WHERE active;"),
    ("LIMIT 10 on incident", "SELECT number, short_description FROM sn.incident LIMIT 10;"),
    ("SELECT * LIMIT 10 on cmdb_ci_server", "SELECT * FROM sn.cmdb_ci_server LIMIT 10;"),
    ("typo in a local table", "SELECT * FROM local_tabel;"),
    ("typo in a ServiceNow table", "SELECT * FROM sn.incidnet;"),
    ("SHOW TABLES", "SELECT count(*) FROM (SHOW TABLES FROM sn);"),
    ("scan 20k rows, 4 fields", "SELECT count(DISTINCT sys_id), count(name), count(element), count(\"value\") FROM sn.sys_choice;"),
]
OFF = "SET servicenow_pushdown = false; "
NEWEST = "SELECT name, element, sys_updated_on FROM sn.sys_dictionary ORDER BY sys_updated_on DESC LIMIT 10;"
CALLER = "SELECT asset_tag, model FROM sn.alm_asset WHERE assigned_to.display = 'Abel Tuter';"
CASES += [("10 newest of 134k rows", NEWEST), ("  ... without pushdown", OFF + NEWEST), ("assets of one person, by name", CALLER),
          ("  ... without pushdown", OFF + CALLER),
          ("cost per status of 2.8k assets", "SELECT * FROM servicenow_aggregate('sn', 'alm_asset', group_by := ['install_status'], sum := ['cost']);"),
          ("  ... in SQL from the records", "SELECT install_status, count(*), sum(cost.amount) FROM sn.alm_asset GROUP BY ALL;")]
WIDE = "SELECT count(DISTINCT sys_id), count(name), count(element), count(internal_type), count(column_label) FROM sn.sys_dictionary;"
CASES += [(f"large scan, {n} stream{'s' * (n > 1)}", f"SET servicenow_max_streams = {n}; {WIDE}") for n in (1, 2, 4)]
only = e.get("ONLY", "")
for name, sql in CASES:
    if only and only not in name + sql:
        continue
    t0 = time.monotonic()
    try:
        r = subprocess.run([e["CLI"], "-unsigned", "-noheader", "-list", "-batch"], input=pre + sql, text=True,
                           capture_output=True, timeout=limit)
        last = (r.stdout.strip().splitlines() or [""])[-1][:40]
        print(f"{name:38} {time.monotonic() - t0:7.1f} s  {last if 'scan' in name and r.returncode == 0 else '' if r.returncode == 0 else 'error (expected for typos)' if 'typo' in name else 'FAILED ' + r.stderr[:200]}")
    except subprocess.TimeoutExpired:
        print(f"{name:38}  stopped after {limit:.0f} s")
PY
