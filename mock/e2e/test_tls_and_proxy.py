from __future__ import annotations

import base64
import socket
import threading

import pytest

PING = "SELECT ok FROM servicenow_ping('sn');"


def data_requests(server) -> list[dict]:
    return [r for r in server.requests() if r["path"].startswith("/api/")]


def test_an_unknown_ca_is_refused_before_credentials_are_sent(tls, run):
    s = tls()
    rc, _, err = run(PING, s.url)
    assert rc != 0 and "SSL" in err
    assert "servicenow_ca_cert_file" in err
    assert data_requests(s) == []


def test_a_wrong_host_name_is_refused(tls, run):
    s = tls("other.example.com")
    rc, _, err = run(PING, s.url, f"SET servicenow_ca_cert_file = '{s.ca_file}';")
    assert rc != 0 and "SSL" in err
    assert data_requests(s) == []


@pytest.mark.parametrize("how", ["setting", "environment"])
def test_a_configured_ca_works(tls, run, how):
    s = tls()
    pre = f"SET servicenow_ca_cert_file = '{s.ca_file}';" if how == "setting" else ""
    rc, out, err = run(PING, s.url, pre, {"SSL_CERT_FILE": s.ca_file} if how == "environment" else None)
    assert rc == 0, err
    assert out.strip().endswith("true")


class ConnectProxy:
    """Accepts CONNECT, records the request head, and tunnels."""

    def __init__(self) -> None:
        self.heads: list[str] = []
        self.sock = socket.create_server(("127.0.0.1", 0))
        self.port = self.sock.getsockname()[1]
        threading.Thread(target=self._serve, daemon=True).start()

    def _serve(self) -> None:
        while True:
            try:
                client, _ = self.sock.accept()
            except OSError:
                return
            threading.Thread(target=self._tunnel, args=(client,), daemon=True).start()

    def _tunnel(self, client: socket.socket) -> None:
        head = b""
        while b"\r\n\r\n" not in head:
            chunk = client.recv(4096)
            if not chunk:
                return
            head += chunk
        self.heads.append(head.decode())
        host, port = head.split()[1].decode().rsplit(":", 1)
        upstream = socket.create_connection((host, int(port)))
        client.sendall(b"HTTP/1.1 200 Connection established\r\n\r\n")

        def pump(a: socket.socket, b: socket.socket) -> None:
            try:
                while data := a.recv(65536):
                    b.sendall(data)
            except OSError:
                pass
            b.close()
        threading.Thread(target=pump, args=(upstream, client), daemon=True).start()
        pump(client, upstream)


@pytest.fixture
def proxy():
    p = ConnectProxy()
    yield p
    p.sock.close()


def test_requests_go_through_the_proxy_with_its_credentials(tls, run, proxy):
    s = tls()
    rc, _, err = run(PING, s.url, f"SET servicenow_ca_cert_file = '{s.ca_file}';",
                     {"HTTPS_PROXY": f"http://pu:p%40ss@127.0.0.1:{proxy.port}"})
    assert rc == 0, err
    assert proxy.heads and proxy.heads[0].startswith(f"CONNECT localhost:{s.port}")
    assert "Proxy-Authorization: Basic " + base64.b64encode(b"pu:p@ss").decode() in proxy.heads[0]


@pytest.mark.parametrize("no_proxy", ["*", "localhost", "localhost:{port}"])
def test_no_proxy(tls, run, proxy, no_proxy):
    s = tls()
    rc, _, err = run(PING, s.url, f"SET servicenow_ca_cert_file = '{s.ca_file}';",
                     {"HTTPS_PROXY": f"http://127.0.0.1:{proxy.port}", "NO_PROXY": no_proxy.format(port=s.port)})
    assert rc == 0, err
    assert proxy.heads == []


def test_an_unusable_proxy_is_an_error_not_a_direct_connection(tls, run):
    s = tls()
    rc, _, err = run(PING, s.url, f"SET servicenow_ca_cert_file = '{s.ca_file}';",
                     {"HTTPS_PROXY": "http://pu:hunter2@127.0.0.1:notaport"})
    assert rc != 0 and "HTTPS_PROXY" in err and "hunter2" not in err
    assert data_requests(s) == []
