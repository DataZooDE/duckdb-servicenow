#!/usr/bin/env python3
"""Run the README's ```sql blocks as one session, top to bottom, in a stock DuckDB CLI against the mock.

A reader follows the page the same way, so it must load the extension itself. Placeholders (instance, user,
password) are replaced by the mock's. The nightly part then runs again in a
new process on the same database file, as it will at the reader's. Usage: CLI=<duckdb> scripts/with_mock.sh python3 scripts/run_readme.py
"""

import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def main() -> int:
    mock = os.environ["SERVICENOW_MOCK_URL"]
    text = (ROOT / "README.md").read_text()
    blocks = re.findall(r"^```sql\n(.*?)^```", text, re.S | re.M)
    # a login needs a browser: test/sql/mock/auth_code.test runs the same calls with a stand-in browser
    interactive = [b for b in blocks if "servicenow_login(" in b]
    blocks = [b for b in blocks if b not in interactive]
    if "duckdb -unsigned" not in text or not blocks or not re.match(r"LOAD '([^']+)';", blocks[0]):
        print("FAIL: the README must say how to start DuckDB (-unsigned), and its first SQL must LOAD the extension")
        return 1
    def session(parts: list[str], db: str) -> str:
        sql = "\n".join(parts).replace("https://acme.service-now.com", mock)
        sql = sql.replace("'svc_duckdb'", "'admin'").replace("PASSWORD '...'", "PASSWORD getenv('SN_PASSWORD')")
        sql = re.sub(r"^(LOAD '[^']+';.*)$", r"\1\nSET servicenow_allow_insecure_loopback = true;", sql, count=1, flags=re.M)
        r = subprocess.run([os.environ["CLI"], db, "-no-agent" if os.environ.get("DUCKDB_HAS_AGENT_MODE") else "-batch",
                            "-unsigned", "-bail"], input=sql, text=True, capture_output=True, cwd=ROOT,
                           env=os.environ | {"DATAZOO_DISABLE_TELEMETRY": "1", "SN_PASSWORD": "mockpass"}, timeout=180)
        return r.stderr.strip() or f"exit code {r.returncode}" if (
            r.returncode or "Error:" in r.stderr or "exception_type" in r.stderr) else ""

    nightly = [b for b in blocks if b.startswith(("-- every night", "-- deletes from the local copy"))]
    if len(nightly) != 2:
        print("FAIL: the README's nightly blocks are missing")
        return 1
    with tempfile.TemporaryDirectory() as tmp:
        db = os.path.join(tmp, "servicenow.duckdb")
        for name, parts in (("all blocks", blocks), ("the second night", [blocks[0], *nightly])):
            if err := session(parts, db):
                print(f"FAIL: README.md, {name}\n{err}")
                return 1
    print(f"README.md: {len(blocks)} SQL blocks ran as one session, and the nightly ones again in a new one "
          f"({len(interactive)} with servicenow_login left to auth_code.test)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
