#!/usr/bin/env python3
"""Run the README's ```sql blocks as one session, top to bottom, in a stock DuckDB CLI against the mock.

A reader follows the page the same way. Its first block installs and loads the extension; here that is
the build under test. The instance and user are replaced by the mock's, the password comes from SN_PASSWORD, and
/srv/mirror/ is a temporary directory. The nightly block then runs again in a new process started in another directory,
as a scheduler does. Usage: CLI=<duckdb> scripts/with_mock.sh python3 scripts/run_readme.py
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
    install = "INSTALL servicenow FROM community;\n"
    if "duckdb -unsigned" not in text or not blocks or not blocks[0].startswith(install + "LOAD servicenow;"):
        print("FAIL: the README must say how to start DuckDB (-unsigned), and its first SQL must INSTALL and LOAD the extension")
        return 1
    blocks[0] = blocks[0][len(install):]  # the reader installs it; here the build under test is loaded
    built = f"LOAD '{ROOT / 'build/release/extension/servicenow/servicenow.duckdb_extension'}';"
    def session(parts: list[str], db: str, cwd: str) -> str:
        # the reader installed it; here it is the build under test
        sql = "\n".join(parts).replace("LOAD servicenow;", built, 1).replace("https://acme.service-now.com", mock).replace("'acme.service-now.com'", "'" + mock.split("://")[1] + "'")
        sql = sql.replace("'svc_duckdb'", "'admin'").replace("/srv/mirror/", os.path.dirname(db) + "/")
        sql = re.sub(r"^(LOAD '[^']+';.*)$", r"\1\nSET servicenow_allow_insecure_loopback = true;", sql, count=1, flags=re.M)
        r = subprocess.run([os.environ["CLI"], db, "-no-agent" if os.environ.get("DUCKDB_HAS_AGENT_MODE") else "-batch",
                            "-unsigned", "-bail"], input=sql, text=True, capture_output=True, cwd=cwd,
                           env=os.environ | {"DATAZOO_DISABLE_TELEMETRY": "1", "SN_PASSWORD": "mockpass"}, timeout=180)
        return r.stderr.strip() or f"exit code {r.returncode}" if (
            r.returncode or "Error:" in r.stderr or "exception_type" in r.stderr) else ""

    nightly = [b for b in blocks if b.startswith("-- every night")]
    if len(nightly) != 1:
        print("FAIL: the README's nightly blocks are missing")
        return 1
    with tempfile.TemporaryDirectory() as tmp:
        db = os.path.join(tmp, "servicenow.duckdb")
        elsewhere = os.path.join(tmp, "elsewhere")  # a scheduler starts the second night in another directory
        os.mkdir(elsewhere)
        for name, parts, cwd in (("all blocks", blocks, tmp), ("the second night", [blocks[0], *nightly], elsewhere)):
            if err := session(parts, db, cwd):
                print(f"FAIL: README.md, {name}\n{err}")
                return 1
    print(f"README.md: {len(blocks)} SQL blocks ran as one session, and the nightly ones again in a new one "
          f"({len(interactive)} with servicenow_login left to auth_code.test)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
