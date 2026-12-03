"""Serve the mock over real HTTP on a free loopback port, as the extension sees it."""

import socket
import threading

import httpx
import pytest

ADMIN = ("admin", "mockpass")


def _free_port() -> int:
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


@pytest.fixture(scope="session")
def base_url():
    from werkzeug.serving import make_server

    from mock_servicenow.app import create_app

    app = create_app()
    port = _free_port()
    server = make_server("127.0.0.1", port, app, threaded=True)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        yield f"http://127.0.0.1:{port}"
    finally:
        server.shutdown()


@pytest.fixture
def client(base_url):
    with httpx.Client(base_url=base_url, auth=ADMIN, timeout=30.0) as c:
        yield c


@pytest.fixture
def anon(base_url):
    with httpx.Client(base_url=base_url, timeout=30.0) as c:
        yield c


@pytest.fixture(autouse=True)
def _reset(base_url):
    httpx.post(f"{base_url}/__mock/reset", timeout=30.0).raise_for_status()
    yield
