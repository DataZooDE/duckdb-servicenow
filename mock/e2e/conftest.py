"""End to end through a stock DuckDB CLI: what SQL tests cannot express (TLS, proxies, signals, sandbox).

Needs CLI and EXT in the environment; scripts/run_e2e_tests.sh sets them.
"""

from __future__ import annotations

import os
import socket
import ssl
import subprocess
import threading
import time

import httpx
import pytest
import trustme

PASSWORD = "mockpass"


def free_port() -> int:
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class Server:
    def __init__(self, ssl_context: ssl.SSLContext | None = None, verify: str | bool = True) -> None:
        from mock_servicenow.server import serve

        from mock_servicenow.app import create_app
        self.port = free_port()
        self.url = f"{'https' if ssl_context else 'http'}://localhost:{self.port}"
        self.httpd = serve(create_app(), "127.0.0.1", self.port, ssl_context=ssl_context)
        threading.Thread(target=self.httpd.serve_forever, daemon=True).start()
        self.control = httpx.Client(base_url=self.url, verify=verify, trust_env=False, timeout=30)

    def requests(self) -> list[dict]:
        return self.control.get("/__mock/requests").json()

    def faults(self, *faults: dict) -> None:
        self.control.post("/__mock/faults", json=list(faults))

    def synthetic(self, name: str, rows: int, **more) -> None:
        self.control.post("/__mock/synthetic", json={"name": name, "rows": rows, **more})

    def close(self) -> None:
        self.control.close()
        self.httpd.shutdown()


@pytest.fixture
def server():
    s = Server()
    yield s
    s.close()


@pytest.fixture(scope="session")
def ca():
    return trustme.CA()


@pytest.fixture
def tls(ca, tmp_path):
    """A mock over HTTPS; `tls(host)` picks the name in its certificate."""
    servers = []
    pem = tmp_path / "ca.pem"
    ca.cert_pem.write_to_path(str(pem))

    def start(host: str = "localhost") -> Server:
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ca.issue_cert(host).configure_cert(ctx)
        s = Server(ctx, verify=False)
        s.ca_file = str(pem)
        servers.append(s)
        return s
    yield start
    for s in servers:
        s.close()


def session(sql: str, url: str, pre: str = "") -> str:
    return (f"LOAD '{os.environ['EXT']}';\nSET servicenow_allow_insecure_loopback = true;\n{pre}\n"
            f"CREATE SECRET sn (TYPE servicenow, INSTANCE '{url}', USERNAME 'admin', PASSWORD '{PASSWORD}');\n{sql}\n")


def popen(sql: str, url: str, pre: str = "", env: dict[str, str] | None = None) -> subprocess.Popen:
    clean = {k: v for k, v in os.environ.items() if "proxy" not in k.lower() and k != "SSL_CERT_FILE"}
    return subprocess.Popen([os.environ["CLI"], "-unsigned", "-noheader", "-list", "-bail", "-c", session(sql, url, pre)],
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                            env=clean | {"DATAZOO_DISABLE_TELEMETRY": "1", "DUCKDB_AGENT_MODE": "0"} | (env or {}))


@pytest.fixture
def run():
    def _run(sql: str, url: str, pre: str = "", env: dict[str, str] | None = None) -> tuple[int, str, str]:
        p = popen(sql, url, pre, env)
        out, err = p.communicate(timeout=60)
        assert PASSWORD not in err and "YWRtaW46bW9ja3Bhc3M=" not in err, "a credential reached the error text"
        return p.returncode, out, err
    return _run


def wait_for(condition, seconds: float = 10.0) -> None:
    end = time.monotonic() + seconds
    while not condition():
        assert time.monotonic() < end, "timed out"
        time.sleep(0.05)
