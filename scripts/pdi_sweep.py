#!/usr/bin/env python3
"""Delete leftover test records (incident.correlation_id, alm_asset.asset_tag 'duckdb-sn-test:...') from the PDI.

Usage: scripts/with_pdi_env.sh uv run --project mock python scripts/pdi_sweep.py [--dry-run]
Aborts without deleting anything if the instance returns a single row that does not carry the tag.
"""

from __future__ import annotations

import argparse
import os
import sys

import httpx

TAG = "duckdb-sn-test:"
TABLES = [("incident", "correlation_id"), ("alm_asset", "asset_tag")]  # (table, the field that carries the tag)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args()
    url = os.environ["SERVICENOW_PDI_URL"].rstrip("/")
    url = url if "://" in url else f"https://{url}"
    auth = (os.environ["SERVICENOW_PDI_USER"], os.environ["SERVICENOW_PDI_PASSWORD"])
    with httpx.Client(base_url=url, auth=auth, timeout=60, headers={"Accept": "application/json"}) as c:
        found: list[tuple[str, str]] = []
        for table, tag_field in TABLES:
            r = c.get(f"/api/now/table/{table}", params={
                "sysparm_query": f"{tag_field}STARTSWITH{TAG}", "sysparm_fields": f"sys_id,{tag_field}",
                "sysparm_limit": 1000})
            if table != "incident" and r.status_code in (400, 403, 404):  # no such table here, or no access to it
                print(f"{table}: not readable here (HTTP {r.status_code}), skipped")
                continue
            r.raise_for_status()
            for row in r.json()["result"]:
                if not (row.get(tag_field) or "").startswith(TAG):
                    print(f"the instance returned an untagged {table}: filter ignored, nothing deleted", file=sys.stderr)
                    return 1
                found.append((table, row["sys_id"]))
        print(f"{len(found)} leftover test record(s)")
        if args.dry_run:
            return 0
        failed = 0
        for table, sys_id in found:
            status = c.delete(f"/api/now/table/{table}/{sys_id}").status_code
            failed += status not in (204, 404)
        if failed:
            print(f"{failed} record(s) could not be deleted", file=sys.stderr)
        return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
