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
    rc, out, err = run(login_secret(server, port, True) + f" SET servicenow_login_browser_command = '{BROWSER}';"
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
    # nothing secret in the stored file is readable as text by accident of a log: the file holds it, the output does not
    assert "refresh_token" not in out


def test_ctrl_c_ends_a_login_and_frees_the_port(server):
    port = free_port()
    setup(server, port)
    p = popen(login_secret(server, port, False) + " SET servicenow_login_browser_command = '/bin/true';"
              " SELECT * FROM servicenow_login('sa');", server.url)

    def listening() -> bool:
        with socket.socket() as s:
            return s.connect_ex(("127.0.0.1", port)) == 0
    wait_for(listening)
    t0 = time.monotonic()
    p.send_signal(signal.SIGINT)
    _, err = p.communicate(timeout=20)
    assert time.monotonic() - t0 < 2.0
    assert p.returncode != 0
    assert not listening()


def test_the_login_page_echoes_nothing(server):
    port = free_port()
    setup(server, port)
    p = popen(login_secret(server, port, False) + " SET servicenow_login_browser_command = '/bin/true';"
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
