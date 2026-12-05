"""servicenow_login across processes and signals (docs/design/phase-11-logins.md §1.1, §2.3)."""

from __future__ import annotations

import os
import signal
import socket
import time
from pathlib import Path

from conftest import free_port, popen, wait_for

ROOT = Path(__file__).resolve().parents[2]
BROWSER = ROOT / "scripts" / "test_browser.sh"


def setup(server, port: int) -> None:
    server.control.post("/__mock/config", json={"redirects": {"mock-public": f"http://localhost:{port}/callback"}})


def login_secret(server, port: int, persistent: bool) -> str:
    kind = "PERSISTENT SECRET" if persistent else "SECRET"
    return (f"CREATE {kind} IF NOT EXISTS sa (TYPE servicenow, PROVIDER oauth_authorization_code, INSTANCE '{server.url}', "
            f"CLIENT_ID 'mock-public', REDIRECT_URI 'http://localhost:{port}/callback');")


def token_requests(server, grant: str) -> int:
    return sum(r["path"] == "/oauth_token.do" and (r.get("body") or "").startswith(f"grant_type={grant}") for r in server.requests())


def test_a_persistent_login_serves_the_next_process(server, run, tmp_path):
    port = free_port()
    setup(server, port)
    server.control.post("/__mock/config", json={"token_ttl": 1})  # every request after the login refreshes
    pre = f"SET secret_directory = '{tmp_path}';"
    env = {"HOME": str(tmp_path)}
    rc, out, err = run(login_secret(server, port, True) + f" SET GLOBAL servicenow_login_browser_command = '{BROWSER}';"
                       " SELECT persisted, stored_in FROM servicenow_login('sa');"
                       " ATTACH '' AS sa (TYPE servicenow, SECRET sa); SELECT count(*) > 0 FROM sa.incident;",
                       server.url, pre, env)
    assert rc == 0, err
    assert out.split()[-2:] == ["true|local_file", "true"]
    assert "could not store" not in err, err
    codes = token_requests(server, "authorization_code")
    # a second process: no login, the stored (and since rotated) refresh token
    rc, out, err = run("ATTACH '' AS sa (TYPE servicenow, SECRET sa); SELECT count(*) > 0 FROM sa.problem;", server.url, pre, env)
    assert rc == 0, err
    assert out.split()[-1] == "true"
    assert token_requests(server, "authorization_code") == codes
    assert token_requests(server, "refresh_token") >= 2


def test_ctrl_c_ends_a_login_and_frees_the_port(server):
    port = free_port()
    setup(server, port)
    p = popen(login_secret(server, port, False) + " SET GLOBAL servicenow_login_browser_command = '/bin/true';"
              " SELECT * FROM servicenow_login('sa');", server.url)

    def listening() -> bool:
        with socket.socket() as s:
            if s.connect_ex(("127.0.0.1", port)) == 0:
                return True
        if socket.has_ipv6:
            with socket.socket(socket.AF_INET6) as s:
                return s.connect_ex(("::1", port)) == 0
        return False
    wait_for(listening)
    t0 = time.monotonic()
    p.send_signal(signal.SIGINT)
    _, err = p.communicate(timeout=20)
    assert time.monotonic() - t0 < 10.0
    assert p.returncode != 0
    assert not listening()


def test_the_login_page_echoes_nothing(server):
    port = free_port()
    setup(server, port)
    p = popen(login_secret(server, port, False) + " SET GLOBAL servicenow_login_browser_command = '/bin/true';"
              " SET servicenow_login_timeout = 5; SELECT * FROM servicenow_login('sa');", server.url)
    try:
        import httpx
        wait_for(lambda: socket.socket().connect_ex(("127.0.0.1", port)) == 0)
        page = httpx.get(f"http://127.0.0.1:{port}/callback?code=<script>x</script>&state=forged", trust_env=False).text
        assert "<script>" not in page and "forged" not in page
        assert "does not belong to a login" in page
    finally:
        p.send_signal(signal.SIGINT)
        p.communicate(timeout=20)


def squat(family: int, address: str, port: int, reuseport: bool = False) -> socket.socket:
    s = socket.socket(family, socket.SOCK_STREAM)
    if reuseport:
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
    s.bind((address, port))
    s.listen(5)  # accepts nothing and says nothing
    return s


def test_a_silent_program_on_the_ipv6_loopback_makes_the_port_busy(server, run):
    if not socket.has_ipv6:
        import pytest
        pytest.skip("no IPv6")
    port = free_port()
    setup(server, port)
    try:
        squatter = squat(socket.AF_INET6, "::1", port)
    except OSError:
        import pytest
        pytest.skip("::1 is not available here")
    try:
        rc, _, err = run(login_secret(server, port, False) + " SET GLOBAL servicenow_login_browser_command = '/bin/true';"
                         " SET servicenow_login_timeout = 3; SELECT * FROM servicenow_login('sa');", server.url)
    finally:
        squatter.close()
    assert rc != 0
    assert "the port is in use" in err, err


def test_a_program_sharing_the_port_with_so_reuseport_makes_it_busy(server, run):
    if not hasattr(socket, "SO_REUSEPORT"):
        import pytest
        pytest.skip("no SO_REUSEPORT")
    port = free_port()
    setup(server, port)
    squatter = squat(socket.AF_INET, "127.0.0.1", port, reuseport=True)
    try:
        rc, _, err = run(login_secret(server, port, False) + " SET GLOBAL servicenow_login_browser_command = '/bin/true';"
                         " SET servicenow_login_timeout = 3; SELECT * FROM servicenow_login('sa');", server.url)
    finally:
        squatter.close()
    assert rc != 0
    assert "the port is in use" in err, err


def test_no_browser_command_runs_without_external_access(server, run, tmp_path):
    port = free_port()
    setup(server, port)
    marker = tmp_path / "ran"
    script = tmp_path / "browser.sh"
    script.write_text(f"#!/bin/sh\ntouch {marker}\n")
    script.chmod(0o755)
    rc, _, err = run(login_secret(server, port, False) + f" SET GLOBAL servicenow_login_browser_command = '{script}';"
                     " SET servicenow_login_timeout = 2; SET enable_external_access = false; SELECT * FROM servicenow_login('sa');",
                     server.url)
    assert rc != 0
    assert not marker.exists()
