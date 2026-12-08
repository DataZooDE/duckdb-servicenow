#!/usr/bin/env bash
# Realistic sessions against the real instance, timed, through the shipped artifact in a stock CLI. Each case is a fresh
# process, as a user starts one. Writes touch only incidents tagged correlation_id 'duckdb-sn-test:...' and delete them again.
# Mistakes print the error text a user sees (for usability reviews). The SQL goes through stdin, never the process list.
# Usage: [LIMIT_S=300] [ONLY=text in a case] scripts/usecases_pdi.sh [build_dir]
set -euo pipefail
cd "$(dirname "$0")/.."
export EXT="$PWD/${1:-build/release}/extension/servicenow/servicenow.duckdb_extension" DATAZOO_DISABLE_TELEMETRY=1
CLI="$(scripts/stock_duckdb.sh "$(git -C duckdb describe --tags --exact-match HEAD)")"
export CLI
WORK="$(mktemp -d)"
export WORK
trap 'rm -rf "$WORK"' EXIT
scripts/with_pdi_env.sh python3 - <<'PY' 2>&1 | scripts/with_pdi_env.sh python3 scripts/redact.py
import os, subprocess, time, uuid
e, limit, work = os.environ, float(os.environ.get("LIMIT_S", "300")), os.environ["WORK"]
q = lambda s: s.replace("'", "''")
url = e["SERVICENOW_PDI_URL"].rstrip("/")
url = url if "://" in url else "https://" + url
tag = "duckdb-sn-test:uc" + uuid.uuid4().hex[:8]
base = f"""LOAD '{e['EXT']}';
CREATE SECRET sn (TYPE servicenow, INSTANCE '{q(url)}', USERNAME '{q(e['SERVICENOW_PDI_USER'])}', PASSWORD '{q(e['SERVICENOW_PDI_PASSWORD'])}');
"""
READ = "ATTACH '' AS sn (TYPE servicenow, SECRET sn);\n"
WRITE = "ATTACH '' AS snw (TYPE servicenow, SECRET sn, READ_ONLY false, ALLOW_DELETE true);\n"
LAKE = f"ATTACH '{work}/local.duckdb' AS lake;\n"


def run(sql: str) -> tuple[subprocess.CompletedProcess, float]:
    t0 = time.monotonic()
    r = subprocess.run([e["CLI"], "-unsigned", "-noheader", "-list", "-batch", "-bail"], input=base + sql, text=True,
                       capture_output=True, timeout=limit)
    return r, time.monotonic() - t0


# (name, setup SQL run untimed in its own process or None, timed SQL, what the last line must say or None)
WRITES = f"INSERT INTO snw.incident (short_description, correlation_id, urgency) SELECT 'usecase ' || i, '{tag}', {{'value': '3'}} FROM range(50) t(i);"
CASES = [
    ("desk: open P1/P2 with names and age", None,
     READ + "SELECT number, short_description, priority.display, assigned_to.display, assignment_group.display, "
     "date_diff('day', opened_at, now()) AS age FROM sn.incident WHERE active AND priority.value IN ('1','2') ORDER BY opened_at;", None),
    ("dashboard: incidents by state and priority (SQL)", None,
     READ + "SELECT state.display, priority.display, count(*) FROM sn.incident GROUP BY ALL ORDER BY ALL;", None),
    ("dashboard: the same, servicenow_aggregate", None,
     READ + "SELECT * FROM servicenow_aggregate('sn', 'incident', group_by := ['state', 'priority']);", None),
    ("join: incidents with the caller's department", None,
     READ + "SELECT u.department.display, count(*) FROM sn.incident i JOIN sn.sys_user u ON i.caller_id.value = u.sys_id "
     "WHERE i.active GROUP BY ALL ORDER BY 2 DESC;", None),
    ("changes updated in the last 30 days", None,
     READ + "SELECT number, short_description, state.display FROM sn.change_request WHERE sys_updated_on > now() - INTERVAL 30 DAY;", None),
    ("cmdb: servers per operating system", None,
     READ + "SELECT os, count(*), avg(ram) FROM sn.cmdb_ci_server GROUP BY ALL ORDER BY 2 DESC;", None),
    ("export: all incident fields to parquet", None,
     READ + f"COPY (SELECT * FROM sn.incident) TO '{work}/incident.parquet' (FORMAT parquet); SELECT count(*) FROM '{work}/incident.parquet';", None),
    ("pasted list filter (servicenow_query)", None,
     READ + "SELECT number, priority.display FROM servicenow_query('sn', 'incident', 'active=true^assignment_groupISNOTEMPTY^ORDERBYDESCsys_updated_on');", None),
    ("same query twice in one session", None,
     READ + "SELECT count(*) FROM sn.incident WHERE active; SELECT count(*) FROM sn.incident WHERE active;", None),
    ("read and write catalog, a query on each", None,
     READ + WRITE + "SELECT count(*) FROM sn.incident WHERE active; SELECT count(*) FROM snw.incident WHERE active;", None),
    ("mirror: first run of incident (all fields)", None,
     READ + LAKE + "SELECT mode, rows_read, duration FROM servicenow_sync('sn', 'incident', target := 'lake.main.incident');", "full"),
    ("mirror: second run, nothing changed", READ + LAKE + "CALL servicenow_sync('sn', 'incident', target := 'lake.main.incident');",
     READ + LAKE + "SELECT mode, rows_read, updated, deletes_by, duration FROM servicenow_sync('sn', 'incident', target := 'lake.main.incident');",
     "incremental"),
    ("writes: insert 50 tagged incidents", None,
     WRITE + WRITES + " SELECT status, count(*) FROM servicenow_last_commit() GROUP BY ALL;", "applied|50"),
    ("writes: update the 50", None,
     WRITE + f"UPDATE snw.incident SET short_description = short_description || ' (checked)' WHERE correlation_id = '{tag}'; "
     "SELECT status, count(*) FROM servicenow_last_commit() GROUP BY ALL;", "applied|50"),
    ("writes: delete the 50", None,
     WRITE + f"DELETE FROM snw.incident WHERE correlation_id = '{tag}'; SELECT status, count(*) FROM servicenow_last_commit() GROUP BY ALL;",
     "applied|50"),
    # what a user sees when they get something wrong: stdout, stderr and the exit status
    ("mistake: comparing a choice struct to text", None, READ + "SELECT count(*) FROM sn.incident WHERE priority = '1';", None),
    ("mistake: unknown column", None, READ + "SELECT number, assigned_too FROM sn.incident LIMIT 1;", None),
    ("mistake: write on the read-only attach", None, READ + "UPDATE sn.incident SET urgency = {'value': '2'} WHERE number = 'INC0000001';", None),
    ("mistake: reference compared to a name", None, READ + "SELECT count(*) FROM sn.incident WHERE caller_id.value = 'Abel Tuter';", None),
    ("mistake: wrong secret name", None, "ATTACH '' AS x (TYPE servicenow, SECRET nosuch);", None),
]
only = e.get("ONLY", "")
try:
    for name, setup, sql, expect in CASES:
        if only and only not in name + sql:
            continue
        try:
            if setup:
                r, _ = run(setup)
                if r.returncode:
                    print(f"{name:48}  setup FAILED {r.stderr.strip()[:300]}")
                    continue
            r, took = run(sql)
            lines = r.stdout.strip().splitlines()
            last = lines[-1] if lines else ""
            if name.startswith("mistake"):
                print(f"{name:48} {took:6.1f} s  exit {r.returncode}; out: {last[:80]!r}; err: {r.stderr.strip()[:400]}")
            elif r.returncode:
                print(f"{name:48} {took:6.1f} s  FAILED {r.stderr.strip()[:300]}")
            elif expect and expect not in "\n".join(lines):
                print(f"{name:48} {took:6.1f} s  UNEXPECTED (wanted {expect!r}): {last[:120]}")
            else:
                print(f"{name:48} {took:6.1f} s  {len(lines)} lines; last: {last[:80]}")
        except subprocess.TimeoutExpired:
            print(f"{name:48}  stopped after {limit:.0f} s")
finally:  # whatever happened, no tagged incident of this run stays behind
    r, _ = run(WRITE + f"DELETE FROM snw.incident WHERE correlation_id = '{tag}';")
PY
