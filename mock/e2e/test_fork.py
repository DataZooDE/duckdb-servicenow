"""A process that forks after a query (Python multiprocessing, pre-fork servers) must not share connections."""

from __future__ import annotations

import os
import shutil
import subprocess

import pytest

SCRIPT = """
import os, sys, duckdb
c = duckdb.connect(config={"allow_unsigned_extensions": "true"})
c.execute(f"LOAD '{os.environ['EXT']}'")
c.execute("SET servicenow_allow_insecure_loopback = true")
c.execute(f"CREATE SECRET sn (TYPE servicenow, INSTANCE '{sys.argv[1]}', USERNAME 'admin', PASSWORD 'mockpass')")
c.execute("SELECT * FROM servicenow_ping('sn')").fetchall()
c.execute("SET threads = 1")
pid = os.fork()
ok = c.execute("SELECT ok FROM servicenow_ping('sn')").fetchone()[0]
if pid == 0:
    os._exit(0 if ok else 1)
sys.exit(os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1]) if ok else 1)
"""


def test_a_forked_child_opens_its_own_connection(server):
    version = subprocess.run([os.environ["CLI"], "--version"], capture_output=True, text=True).stdout.split()[0].lstrip("v")
    cmd = [shutil.which("uv"), "run", "--no-project", "--with", f"duckdb=={version}", "python", "-c", SCRIPT, server.url]
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=120,
                       env=os.environ | {"DATAZOO_DISABLE_TELEMETRY": "1"})
    if "No solution found" in r.stderr or "no version of duckdb" in r.stderr:
        pytest.skip(f"no Python package duckdb=={version}")
    assert r.returncode == 0, r.stderr[-800:]
    conns = [x["conn"] for x in server.requests() if x["path"].startswith("/api/")]
    assert len(conns) == 3 and len(set(conns)) == 2, conns
