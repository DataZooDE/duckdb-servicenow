"""One target (mock or PDI), tagged test records, and recorded observations."""

from __future__ import annotations

import json
import os
import secrets
import socket
import threading
from pathlib import Path

import httpx
import pytest

OBSERVED = Path(__file__).parent / "observed"
TAG = "duckdb-sn-test:"


def pytest_addoption(parser):
    parser.addoption("--target", choices=["mock", "pdi"], default="mock")


def pytest_configure(config):
    config.addinivalue_line("markers", "mock_only: needs the mock's control endpoints")
    config._observed = {}


def pytest_collection_modifyitems(config, items):
    if config.getoption("--target") == "pdi":
        for item in items:
            if item.get_closest_marker("mock_only"):
                item.add_marker(pytest.mark.skip(reason="cannot be provoked on a PDI"))


def pytest_terminal_summary(terminalreporter, config):
    if config.getoption("--target") == "mock" and not (OBSERVED / "pdi.json").exists():
        terminalreporter.write_line("NOTE: observed/pdi.json is missing: the mock was compared with no real instance.")


def pytest_sessionfinish(session, exitstatus):
    seen = session.config._observed
    target = session.config.getoption("--target")
    # a partial run (-k, a failure) must not overwrite the reference
    if seen and exitstatus == 0 and not session.config.option.keyword:
        OBSERVED.mkdir(exist_ok=True)
        (OBSERVED / f"{target}.json").write_text(json.dumps(seen, indent=2, sort_keys=True) + "\n")


@pytest.fixture(scope="session")
def target(pytestconfig) -> str:
    return pytestconfig.getoption("--target")


@pytest.fixture(scope="session")
def client(target):
    if target == "pdi":
        missing = [v for v in ("URL", "USER", "PASSWORD") if not os.environ.get(f"SERVICENOW_PDI_{v}")]
        if missing:
            pytest.exit("PDI credentials are not set: " + ", ".join(f"SERVICENOW_PDI_{m}" for m in missing), 2)
        url = os.environ["SERVICENOW_PDI_URL"].rstrip("/")
        url = url if url.startswith("https://") else f"https://{url}"
        with httpx.Client(base_url=url, timeout=60.0, headers={"Accept": "application/json"},
                          auth=(os.environ["SERVICENOW_PDI_USER"], os.environ["SERVICENOW_PDI_PASSWORD"])) as c:
            r = c.get("/api/now/table/sys_properties", params={
                "sysparm_query": "name=glide.buildname", "sysparm_fields": "value", "sysparm_limit": 1})
            if "json" not in r.headers.get("content-type", ""):
                pytest.exit("the PDI answered with HTML: it is hibernating, wake it at developer.servicenow.com", 3)
            if r.status_code == 401:
                pytest.exit("the PDI rejected the credentials (401)", 4)
            yield c
        return
    from werkzeug.serving import make_server

    from mock_servicenow.app import create_app

    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
    server = make_server("127.0.0.1", port, create_app(), threaded=True)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    with httpx.Client(base_url=f"http://127.0.0.1:{port}", auth=("admin", "mockpass"), timeout=30.0) as c:
        yield c
    server.shutdown()


@pytest.fixture
def observe(pytestconfig, target):
    reference = OBSERVED / "pdi.json"
    expected = json.loads(reference.read_text()) if target == "mock" and reference.exists() else {}

    def _observe(key: str, value):
        pytestconfig._observed[key] = value
        if key in expected and not key.startswith("env."):  # env.*: a property of the test user
            assert value == expected[key], f"the mock differs from the PDI in {key}"
    return _observe


class Records:
    """Tagged incidents, created through the API and deleted at the end."""

    def __init__(self, client: httpx.Client) -> None:
        self.client = client
        self.tag = TAG + secrets.token_hex(6)
        self.ids: list[str] = []

    def create(self, **values) -> str:
        sys_id = values.pop("sys_id", None) or secrets.token_hex(16)
        body = {"sys_id": sys_id, "correlation_id": self.tag, **values}
        r = self.client.post("/api/now/table/incident", json=body, params={"sysparm_fields": "sys_id"})
        assert r.status_code == 201, f"insert failed: HTTP {r.status_code}"
        created = r.json()["result"]["sys_id"]
        self.ids.append(created)
        return created

    def query(self, encoded: str, fields: str = "sys_id", **params) -> list[dict]:
        """Rows among the tagged records that match the encoded query."""
        q = f"correlation_id={self.tag}" + (f"^{encoded}" if encoded else "")
        r = self.client.get("/api/now/table/incident", params={
            "sysparm_query": q, "sysparm_fields": fields, "sysparm_limit": 1000, **params})
        assert r.status_code == 200, f"{encoded}: HTTP {r.status_code} {r.text[:200]}"
        return r.json()["result"]

    def match(self, encoded: str) -> set[str]:
        return {r["sys_id"] for r in self.query(encoded)}

    def cleanup(self) -> None:
        for sys_id in self.ids:
            self.client.delete(f"/api/now/table/incident/{sys_id}")


@pytest.fixture
def records(client):
    r = Records(client)
    yield r
    r.cleanup()
