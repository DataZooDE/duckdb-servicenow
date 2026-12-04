#!/usr/bin/env python3
"""Run the README's ```sql blocks as one session, top to bottom, in a stock DuckDB CLI against the mock.

A reader follows the page the same way, so it must load the extension itself. Placeholders (instance, user,
password) are replaced by the mock's. Usage: CLI=<duckdb> scripts/with_mock.sh python3 scripts/run_readme.py
"""

import os
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def main() -> int:
    mock = os.environ["SERVICENOW_MOCK_URL"]
    text = (ROOT / "README.md").read_text()
    blocks = re.findall(r"^```sql\n(.*?)^```", text, re.S | re.M)
    if "duckdb -unsigned" not in text or not blocks or not re.match(r"LOAD '([^']+)';", blocks[0]):
        print("FAIL: the README must say how to start DuckDB (-unsigned), and its first SQL must LOAD the extension")
        return 1
    sql = "\n".join(blocks).replace("https://acme.service-now.com", mock)
    sql = sql.replace("'svc_duckdb'", "'admin'").replace("PASSWORD '...'", "PASSWORD 'mockpass'")
    sql = re.sub(r"^(LOAD '[^']+';.*)$", r"\1\nSET servicenow_allow_insecure_loopback = true;", sql, count=1, flags=re.M)
    r = subprocess.run([os.environ["CLI"], "-no-agent" if os.environ.get("DUCKDB_HAS_AGENT_MODE") else "-batch", "-unsigned",
                        "-bail"], input=sql, text=True, capture_output=True, cwd=ROOT,
                       env=os.environ | {"DATAZOO_DISABLE_TELEMETRY": "1"}, timeout=180)
    if r.returncode or "Error:" in r.stderr or "exception_type" in r.stderr:
        print(f"FAIL: README.md\n{r.stderr.strip()}")
        return 1
    print(f"README.md: {len(blocks)} SQL blocks ran as one session")
    return 0


if __name__ == "__main__":
    sys.exit(main())
