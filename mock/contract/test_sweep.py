"""scripts/pdi_sweep.py deletes records, so it must only ever touch tagged ones."""

from __future__ import annotations

import os
import subprocess
import sys
from pathlib import Path

import pytest

SWEEP = Path(__file__).resolve().parents[2] / "scripts" / "pdi_sweep.py"
INC = "/api/now/table/incident"
pytestmark = pytest.mark.mock_only


def sweep(client, *args) -> subprocess.CompletedProcess:
    env = os.environ | {"SERVICENOW_PDI_URL": str(client.base_url), "SERVICENOW_PDI_USER": "admin",
                        "SERVICENOW_PDI_PASSWORD": "mockpass"}
    return subprocess.run([sys.executable, str(SWEEP), *args], env=env, capture_output=True, text=True, timeout=60)


def count(client) -> int:
    return int(client.get(INC, params={"sysparm_limit": 1}).headers["X-Total-Count"])


def test_sweeps_only_tagged_records(client):
    before = count(client)
    for tag in ("duckdb-sn-test:a", "duckdb-sn-test:b", "duckdb-sn-tester", "x duckdb-sn-test:c"):
        client.post(INC, json={"correlation_id": tag, "short_description": "s"})
    dry = sweep(client, "--dry-run")
    assert dry.returncode == 0 and "2" in dry.stdout and count(client) == before + 4
    done = sweep(client)
    assert done.returncode == 0, done.stderr
    assert count(client) == before + 2
    assert "mockpass" not in done.stdout + done.stderr


def test_refuses_rows_the_filter_should_have_excluded(client):
    """A real instance silently drops a condition it does not understand and returns everything."""
    before = count(client)
    client.post("/__mock/faults", json=[{"path": INC, "method": "GET", "ignore_query": True, "times": 99}])
    r = sweep(client)
    client.post("/__mock/faults", json=[])
    assert r.returncode != 0 and "untagged" in r.stderr
    assert count(client) == before
