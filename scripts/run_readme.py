#!/usr/bin/env python3
"""Run the README's ```sql blocks as one session, top to bottom, in a stock DuckDB CLI against the mock.

A reader follows the page the same way. Its first block installs and loads the extension; here that is
the build under test. The instance and user are replaced by the mock's, the password comes from SN_PASSWORD, and
/srv/mirror/ is a temporary directory. The nightly block then runs again in a new process started in another directory,
as a scheduler does. Usage: CLI=<duckdb> scripts/with_mock.sh python3 scripts/run_readme.py
"""

import os
import sys
import tempfile

import docs_session

ROOT = docs_session.ROOT


def main() -> int:
    text = (ROOT / "README.md").read_text()
    blocks = docs_session.sql_blocks(text)
    # a login needs a browser: test/sql/mock/auth_code.test runs the same calls with a stand-in browser
    interactive = [b for b in blocks if "servicenow_login(" in b]
    blocks = [b for b in blocks if b not in interactive]
    install = "INSTALL servicenow FROM community;\n"
    if "duckdb -unsigned" not in text or not blocks or not blocks[0].startswith(install + "LOAD servicenow;"):
        print("FAIL: the README must say how to start DuckDB (-unsigned), and its first SQL must INSTALL and LOAD the extension")
        return 1
    blocks[0] = blocks[0][len(install):]  # the reader installs it; here the build under test is loaded
    nightly = [b for b in blocks if b.startswith("-- every night")]
    if len(nightly) != 1:
        print("FAIL: the README's nightly blocks are missing")
        return 1
    with tempfile.TemporaryDirectory() as tmp:
        db = os.path.join(tmp, "servicenow.duckdb")
        elsewhere = os.path.join(tmp, "elsewhere")  # a scheduler starts the second night in another directory
        os.mkdir(elsewhere)
        for name, parts, cwd in (("all blocks", blocks, tmp), ("the second night", [blocks[0], *nightly], elsewhere)):
            if err := docs_session.run(parts, db, cwd):
                print(f"FAIL: README.md, {name}\n{err}")
                return 1
    print(f"README.md: {len(blocks)} SQL blocks ran as one session, and the nightly ones again in a new one "
          f"({len(interactive)} with servicenow_login left to auth_code.test)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
