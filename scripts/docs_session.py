"""Run documentation SQL in a stock DuckDB CLI against the mock: shared by run_readme.py and run_skills.py.

The pages are written for a reader's instance (acme.service-now.com, the user svc_duckdb, /srv/mirror/). Here the
build under test is loaded, the instance and user are the mock's, the password comes from SN_PASSWORD, and /srv/mirror/
is a temporary directory.
"""

import os
import re
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BUILT = f"LOAD '{ROOT / 'build/release/extension/servicenow/servicenow.duckdb_extension'}';"


def sql_blocks(text: str) -> list[str]:
    """The ```sql fences of a markdown page, in order."""
    return re.findall(r"^```sql\n(.*?)^```", text, re.S | re.M)


def substitute(sql: str, mock: str, db: str) -> str:
    """The page's SQL as it runs against the mock: the build loaded, the mock as the instance, a temporary mirror dir."""
    sql = sql.replace("LOAD servicenow;", BUILT, 1).replace("https://acme.service-now.com", mock)
    sql = sql.replace("'acme.service-now.com'", "'" + mock.split("://")[1] + "'")
    sql = sql.replace("'svc_duckdb'", "'admin'").replace("/srv/mirror/", os.path.dirname(db) + "/")
    return re.sub(r"^(LOAD '[^']+';.*)$", r"\1\nSET servicenow_allow_insecure_loopback = true;", sql, count=1, flags=re.M)


def env() -> dict[str, str]:
    """The CLI's environment: no telemetry, and no agent mode (AI_AGENT changes the CLI's output where it has one)."""
    return {k: v for k, v in os.environ.items() if k != "AI_AGENT"} | {"DATAZOO_DISABLE_TELEMETRY": "1"}


def run(parts: list[str], db: str, cwd: str) -> str:
    """Run the parts as one CLI session that stops at the first error. Returns the error, or '' if all ran."""
    sql = substitute("\n".join(parts), os.environ["SERVICENOW_MOCK_URL"], db)
    r = subprocess.run([os.environ["CLI"], db, "-no-agent" if os.environ.get("DUCKDB_HAS_AGENT_MODE") else "-batch",
                        "-unsigned", "-bail"], input=sql, text=True, capture_output=True, cwd=cwd,
                       env=env() | {"SN_PASSWORD": "mockpass"}, timeout=180)
    if r.returncode or "Error:" in r.stderr or "exception_type" in r.stderr:
        return r.stderr.strip() or f"exit code {r.returncode}"
    return ""
