#!/usr/bin/env python3
"""Run the ```sql blocks of the README in a stock DuckDB CLI against the mock: the docs cannot drift.

Usage: CLI=<duckdb> EXT=<servicenow.duckdb_extension> scripts/with_mock.sh python3 scripts/run_readme.py [file.md ...]
Each block runs in its own session; placeholders (instance, user, password) are replaced by the mock's.
"""

import os
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PRELUDE = f"LOAD '{os.environ['EXT']}';\nSET servicenow_allow_insecure_loopback = true;\n"


def main() -> int:
    mock = os.environ["SERVICENOW_MOCK_URL"]
    files = [Path(a) for a in sys.argv[1:]] or [ROOT / "README.md"]
    failed = total = 0
    for path in files:
        for m in re.finditer(r"^```sql\n(.*?)^```", path.read_text(), re.S | re.M):
            line = path.read_text()[: m.start()].count("\n") + 1
            sql = m.group(1).replace("https://acme.service-now.com", mock)
            sql = sql.replace("'svc_duckdb'", "'admin'").replace("PASSWORD '...'", "PASSWORD 'mockpass'")
            total += 1
            r = subprocess.run([os.environ["CLI"], "-unsigned", "-bail", "-batch"], input=PRELUDE + sql, text=True,
                               capture_output=True, env=os.environ | {"DATAZOO_DISABLE_TELEMETRY": "1"}, timeout=120)
            if r.returncode or "Error:" in r.stderr:
                failed += 1
                print(f"FAIL {path.name}:{line}\n{r.stderr.strip()}\n")
            else:
                print(f"ok {path.name}:{line}")
    print(f"{total - failed} of {total} SQL blocks ran")
    return 1 if failed or not total else 0


if __name__ == "__main__":
    sys.exit(main())
