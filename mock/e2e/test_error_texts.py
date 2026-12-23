"""What a user reads when a request fails, and what is sent again: the full texts, through a stock CLI."""

from __future__ import annotations

import base64
import os
import re
import socket
import ssl
import subprocess
import threading
import time
from pathlib import Path

import pytest

from conftest import free_port, session

PING = "SELECT ok FROM servicenow_ping('sn');"
TABLE = "/api/now/table/sys_db_object"
NO_RETRY = "SET servicenow_max_retries = 0;"
REACH = "Check that the instance is up and reachable from this machine; behind a proxy, set HTTPS_PROXY before starting DuckDB"
READ_ADVICE = REACH + "; servicenow_max_retries sets how often a read is retried"
MTLS_ADVICE = ". If the instance requires a client certificate (mTLS), give the secret CLIENT_CERT_PATH and CLIENT_KEY_PATH"
TLS_ADVICE = ("If the instance or a proxy uses a private CA, name its certificate file in servicenow_ca_cert_file. If the instance "
              "requires a client certificate (mTLS), give the secret CLIENT_CERT_PATH and CLIENT_KEY_PATH, and check that the instance "
              "trusts that certificate")
OAUTH = "/oauth_token.do"


def error(err: str) -> str:
    """The error of a CLI run on one line, without the CLI's own frame."""
    return re.sub(r"\s+", " ", err).strip()


class Raw:
    """Accepts connections and does with each what `serve(sock)` says; keeps what it read."""

    def __init__(self, serve) -> None:
        self.received: list[bytes] = []
        self.listener = socket.create_server(("127.0.0.1", 0))
        self.port = self.listener.getsockname()[1]
        self.serve = serve
        threading.Thread(target=self._accept, daemon=True).start()

    def _accept(self) -> None:
        while True:
            try:
                sock, _ = self.listener.accept()
            except OSError:
                return
            threading.Thread(target=self._one, args=(sock,), daemon=True).start()

    def _one(self, sock: socket.socket) -> None:
        try:
            self.serve(self, sock)
        except OSError:
            pass
        sock.close()

    def head(self, sock) -> bytes:
        data = b""
        while b"\r\n\r\n" not in data:
            chunk = sock.recv(65536)
            if not chunk:
                break
            data += chunk
        self.received.append(data)
        return data


@pytest.fixture
def raw():
    made = []

    def start(serve) -> Raw:
        made.append(Raw(serve))
        return made[-1]
    yield start
    for r in made:
        r.listener.close()


def oauth(server, provider: str = "oauth_client_credentials", more: str = "", secret: str = "mock-secret") -> str:
    return (f"CREATE SECRET o (TYPE servicenow, PROVIDER {provider}, INSTANCE '{server.url}', CLIENT_ID 'mock-client', "
            f"CLIENT_SECRET '{secret}'{more});")


def sent(server, path: str) -> list[dict]:
    return [r for r in server.requests() if r["path"] == path]


# --- no connection ---------------------------------------------------------------------------------------------------------------

def test_nobody_listens(run):
    rc, _, err = run("SET servicenow_max_retries = 1;" + PING, f"http://localhost:{free_port()}")
    assert rc != 0
    assert f"IO Error: ServiceNow request GET {TABLE} failed after 2 attempts: Could not establish connection. {READ_ADVICE}" == error(err)


def test_an_unknown_host(run):
    rc, _, err = run(NO_RETRY + PING, "https://no-such-host.invalid")
    assert rc != 0
    assert f"IO Error: ServiceNow request GET {TABLE} failed: Could not establish connection. {READ_ADVICE}" == error(err)


def test_the_connection_closes_before_the_answer(run, raw):
    r = raw(lambda self, s: self.head(s))
    rc, _, err = run(NO_RETRY + PING, f"http://localhost:{r.port}")
    assert rc != 0
    assert f"IO Error: ServiceNow request GET {TABLE} failed: Failed to read connection. {READ_ADVICE}" == error(err)
    assert len(r.received) == 1


def test_a_write_that_got_no_answer_is_not_sent_again(server, run):
    write = "ATTACH '' AS sn (TYPE servicenow, SECRET sn, READ_ONLY false); SELECT * FROM servicenow_request('sn', 'POST', '/api/now/table/incident', body := '{}');"
    server.faults({"path": "/api/now/table/incident", "method": "POST", "close_before": True, "times": 9})
    rc, _, err = run(write, server.url)
    assert rc != 0
    assert f"ServiceNow request POST /api/now/table/incident failed: Failed to read connection. {REACH}" in error(err)
    assert error(err).endswith(". The instance may have received the POST: check before sending it again")
    assert len(sent(server, "/api/now/table/incident")) == 1


def test_a_write_that_never_left_is_an_error_at_once(run, raw):
    def reads(self, sock):
        while self.head(sock):
            if self.listener.fileno() >= 0:
                self.listener.shutdown(socket.SHUT_RDWR)  # nobody else can connect from now on
                self.listener.close()
            sock.sendall(b'HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 14\r\n\r\n{"result": []}')
    r = raw(reads)
    t0 = time.monotonic()
    rc, _, err = run("SELECT ok FROM servicenow_ping('sn'); ATTACH '' AS sn (TYPE servicenow, SECRET sn, READ_ONLY false); "
                     "SELECT * FROM servicenow_request('sn', 'POST', '/api/now/table/incident', body := '{}');", f"http://localhost:{r.port}")
    assert rc != 0
    assert f"ServiceNow request POST /api/now/table/incident failed: Could not establish connection. {REACH}" in error(err)
    assert time.monotonic() - t0 < 5  # without the pauses of a read


@pytest.mark.parametrize("status, times", [(429, 3), (503, 1), (500, 1), (401, 1)])
def test_a_write_is_repeated_after_429_only(server, run, status, times):
    server.faults({"path": "/api/now/table/incident", "method": "POST", "status": status, "headers": {"Retry-After": "0"}, "times": 9})
    rc, out, err = run("SET servicenow_max_retries = 2; ATTACH '' AS sn (TYPE servicenow, SECRET sn, READ_ONLY false); "
                       "SELECT http_status FROM servicenow_request('sn', 'POST', '/api/now/table/incident', body := '{}');", server.url)
    assert rc == 0, err
    assert out.split()[-1] == str(status)
    assert len(sent(server, "/api/now/table/incident")) == times


@pytest.mark.parametrize("status, times", [(429, 3), (502, 3), (503, 3), (504, 3), (500, 1), (401, 1), (404, 1)])
def test_a_read_is_repeated_after(server, run, status, times):
    server.faults({"path": TABLE, "status": status, "headers": {"Retry-After": "0"}, "message": "no", "times": 9})
    rc, _, err = run("SET servicenow_max_retries = 2;" + PING, server.url)
    assert rc != 0 and f"ServiceNow {status} on GET {TABLE}: no" in error(err)
    assert ("after 3 attempts" in err) == (status in (429, 502, 503, 504))
    assert len(sent(server, TABLE)) == times


# --- TLS -------------------------------------------------------------------------------------------------------------------------

def tls_error(why: str) -> str:
    return f"IO Error: ServiceNow request GET {TABLE} failed: {why}. {TLS_ADVICE}"


def test_tls_errors(tls, run, tmp_path):
    s = tls()
    rc, _, err = run(PING, s.url)
    assert rc != 0 and error(err) == tls_error("SSL server verification failed")
    other = tls("other.example.com")
    rc, _, err = run(PING, other.url, f"SET servicenow_ca_cert_file = '{other.ca_file}';")
    assert rc != 0 and error(err) == tls_error("SSL server hostname verification failed")


@pytest.mark.parametrize("content", [None, "no certificate"])
def test_a_ca_file_that_cannot_be_used(tls, run, tmp_path, content):
    s = tls()
    file = tmp_path / "bad.pem"
    if content:
        file.write_text(content)
    rc, _, err = run(PING, s.url, f"SET servicenow_ca_cert_file = '{file}';")
    assert rc != 0 and error(err) == tls_error("SSL certificate loading failed")
    rc, _, err = run(PING, s.url, env={"SSL_CERT_FILE": str(file)})
    assert rc != 0 and error(err) == tls_error("SSL certificate loading failed")


def test_the_setting_wins_over_the_environment_and_may_be_relative(tls, run, tmp_path):
    s = tls()
    rc, _, err = run(PING, s.url, f"SET servicenow_ca_cert_file = '{s.ca_file}';", {"SSL_CERT_FILE": str(tmp_path / "missing.pem")})
    assert rc == 0, err


def test_a_server_that_speaks_no_tls(server, run):
    rc, _, err = run(PING, server.url.replace("http:", "https:"))
    # nothing went out, so it is tried again; a refused certificate is not
    assert rc != 0 and error(err) == tls_error("SSL connection failed").replace(" failed: ", " failed after 3 attempts: ", 1)


def test_a_secure_connection_that_closes_before_the_answer_names_the_client_certificate(run, raw, ca, tmp_path):
    pem = tmp_path / "ca.pem"
    ca.cert_pem.write_to_path(str(pem))
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ca.issue_cert("localhost").configure_cert(ctx)
    r = raw(lambda self, s: self.head(ctx.wrap_socket(s, server_side=True)))
    rc, _, err = run(NO_RETRY + PING, f"https://localhost:{r.port}", f"SET servicenow_ca_cert_file = '{pem}';")
    assert rc != 0
    assert f"IO Error: ServiceNow request GET {TABLE} failed: Failed to read connection. {READ_ADVICE}{MTLS_ADVICE}" == error(err)


# --- proxy -----------------------------------------------------------------------------------------------------------------------

def test_a_proxy_that_refuses(tls, run, raw):
    s = tls()

    def refuse(self, sock):
        self.head(sock)
        sock.sendall(b"HTTP/1.1 407 Proxy Authentication Required\r\nContent-Length: 0\r\n\r\n")
    p = raw(refuse)
    rc, _, err = run(PING, s.url, f"SET servicenow_ca_cert_file = '{s.ca_file}';", {"HTTPS_PROXY": f"http://u:hunter2@127.0.0.1:{p.port}"})
    assert rc != 0 and "hunter2" not in err
    where = s.url.split("//")[1]
    assert error(err) == (f"IO Error: ServiceNow request GET {TABLE} failed: the proxy 127.0.0.1 refused to connect to {where} (status 407). "
                          + READ_ADVICE)
    assert len(p.received) == 1  # it would refuse again


def test_a_proxy_that_is_not_there(tls, run):
    s = tls()
    rc, _, err = run(NO_RETRY + PING, s.url, f"SET servicenow_ca_cert_file = '{s.ca_file}';", {"HTTPS_PROXY": f"http://127.0.0.1:{free_port()}"})
    assert rc != 0
    assert f"IO Error: ServiceNow request GET {TABLE} failed: Could not establish connection. {READ_ADVICE}" == error(err)


def test_an_http_instance_needs_no_proxy(server, run):
    rc, _, err = run(PING, server.url, env={"HTTPS_PROXY": "http://127.0.0.1:notaport", "HTTP_PROXY": "http://127.0.0.1:1"})
    assert rc == 0, err


# --- what goes over the wire -----------------------------------------------------------------------------------------------------

def test_the_request_as_it_is_sent(run, raw):
    body = b'{"result": [{"a": 1}]}'

    def answer(self, sock):
        self.head(sock)
        sock.sendall(b"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nLink: <a>\r\nLink: <b>\r\nX-A: 1\r\nContent-Length: %d\r\n\r\n" % len(body) + body)
    r = raw(answer)
    rc, out, err = run("ATTACH '' AS sn (TYPE servicenow, SECRET sn); SELECT headers, body FROM servicenow_request('sn', 'GET', '/api/x/a%20b,c', "
                       "params := MAP {'q': 'a=1^b>2 é/?&+', 'sysparm_fields': 'a,b'});", f"http://localhost:{r.port}")
    assert rc == 0, err
    head = r.received[-1].decode()
    lines = head.split("\r\n")
    assert lines[0] == "GET /api/x/a%20b,c?q=a%3D1%5Eb%3E2%20%C3%A9%2F%3F%26%2B&sysparm_fields=a,b HTTP/1.1"
    names = sorted(line.split(":")[0].lower() for line in lines[1:] if line)
    assert [n for n in names if n not in ("connection", "accept-encoding")] == ["accept", "authorization", "host", "user-agent", "x-useragent"]
    assert "Authorization: Basic " + base64.b64encode(b"admin:mockpass").decode() in lines
    assert "gzip" not in head
    assert out.strip().endswith('{content-length=22, content-type=application/json, link=\'<a>,<b>\', x-a=1}|{"result": [{"a": 1}]}')


def test_a_redirect_is_not_followed(server, run, raw):
    other = raw(lambda self, s: self.head(s))
    server.faults({"path": TABLE, "status": 302, "headers": {"Location": f"http://localhost:{other.port}/x"}, "message": "moved", "times": 9})
    rc, _, err = run(PING, server.url)
    assert rc != 0 and error(err) == f"IO Error: ServiceNow 302 on GET {TABLE}: moved"
    time.sleep(0.2)
    assert other.received == []


def test_an_echoed_secret_is_removed_in_every_form(server, run):
    secret = 'mock"/sec ret+1'
    server.control.post("/__mock/config", json={"clients": {"mock-client": secret}})
    forms = [secret, "mock%22%2Fsec%20ret%2B1", 'mock\\"/sec ret+1', 'mock\\"\\/sec ret+1']
    server.faults({"path": TABLE, "status": 403, "text": "echo " + " | ".join(forms), "times": 1})
    rc, _, err = run(oauth(server, secret=secret) + " SELECT ok FROM servicenow_ping('o');", server.url)
    assert rc != 0 and "echo *** | *** | *** | ***. " in error(err), err
    basic = base64.b64encode(b"admin:mockpass").decode()
    server.faults({"path": TABLE, "status": 403, "text": f"echo {basic} mockpass", "times": 1})
    rc, _, err = run(PING, server.url)
    assert rc != 0 and "echo *** ***. " in error(err), err


# --- tokens ----------------------------------------------------------------------------------------------------------------------

PING_O = " SELECT ok FROM servicenow_ping('o');"


def test_client_credentials_share_the_connection_of_their_token(server, run):
    rc, _, err = run(oauth(server) + PING_O, server.url)
    assert rc == 0, err
    assert len({r["conn"] for r in server.requests()}) == 1 and len(server.requests()) == 2


def test_client_credentials_errors(server, run):
    rc, _, err = run(oauth(server, secret="wrong-secret") + PING_O, server.url)
    assert rc != 0 and "wrong-secret" not in err
    assert error(err) == (f"IO Error: ServiceNow 401 on POST {OAUTH}: access_denied (Client authentication failed). {server.url} rejected the login of "
                          "secret 'o'. Check its CLIENT_ID and CLIENT_SECRET")
    server.faults({"path": OAUTH, "status": 500, "message": "broken", "times": 9})
    rc, _, err = run(oauth(server) + PING_O, server.url)
    assert rc != 0 and error(err) == f"IO Error: ServiceNow 500 on POST {OAUTH}: broken"
    server.faults({"path": OAUTH, "status": 503, "headers": {"Retry-After": "0"}, "message": "busy", "times": 9})
    rc, _, err = run("SET servicenow_max_retries = 1;" + oauth(server) + PING_O, server.url)
    assert rc != 0 and error(err) == (f"IO Error: ServiceNow 503 on POST {OAUTH}: busy. The instance or a proxy in front of it was not available after 2 "
                                      "attempts. Try again later; servicenow_max_retries sets how often a read is repeated")
    server.faults({"path": OAUTH, "status": 200, "body": {"scope": "x"}, "times": 9})
    rc, _, err = run(oauth(server) + PING_O, server.url)
    assert rc != 0 and error(err) == (f"IO Error: ServiceNow token response from {server.url}{OAUTH} has no access_token. Check that CLIENT_ID belongs to "
                                      "an OAuth client on this instance that allows the client credentials grant")
    server.faults({"path": OAUTH, "close_before": True, "times": 9})
    before = len(sent(server, OAUTH))
    rc, _, err = run("SET servicenow_max_retries = 1;" + oauth(server) + PING_O, server.url)
    assert rc != 0 and error(err) == f"IO Error: ServiceNow request POST {OAUTH} failed after 2 attempts: Failed to read connection. {REACH}"
    assert len(sent(server, OAUTH)) == before + 2


@pytest.fixture
def jwt(server, tmp_path):
    """A secret of provider oauth_jwt_bearer that the mock accepts."""
    key, pub = tmp_path / "jwt.key", tmp_path / "jwt.pub"
    subprocess.run(["openssl", "genpkey", "-quiet", "-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:2048", "-out", str(key)], check=True, capture_output=True)
    subprocess.run(["openssl", "pkey", "-in", str(key), "-pubout", "-out", str(pub)], check=True)
    server.control.post("/__mock/config", json={"jwt_clients": {"mock-client": {"public_pem": pub.read_text(), "kid": "k", "secret": True}}})
    return oauth(server, "oauth_jwt_bearer", f", JWT_SUBJECT 'admin', JWT_KEY_ID 'k', PRIVATE_KEY_PATH '{key}'")


def assertions(server) -> list[str]:
    return [re.search(r"assertion=([^&]*)", r["body"]).group(1) for r in sent(server, OAUTH)]


@pytest.mark.parametrize("status", [429, 502, 503, 504])
def test_a_busy_instance_gets_a_new_assertion(server, run, jwt, status):
    server.faults({"path": OAUTH, "status": status, "headers": {"Retry-After": "0"}, "times": 1})
    rc, _, err = run(jwt + PING_O, server.url)
    assert rc == 0, err
    a = assertions(server)
    assert len(a) == 2 and a[0] != a[1]


def test_jwt_errors(server, run, jwt):
    server.faults({"path": OAUTH, "status": 500, "message": "broken", "times": 9})
    rc, _, err = run(jwt + PING_O, server.url)
    assert rc != 0 and error(err) == (
        "IO Error: ServiceNow refused the JWT of secret 'o' (an OAuth error). Check that JWT_KEY_ID names the certificate of PRIVATE_KEY_PATH in the "
        "instance's JWT verifier map, and that JWT_SUBJECT is a user's user_name")
    server.faults({"path": OAUTH, "status": 200, "body": {}, "times": 9})
    rc, _, err = run(jwt + PING_O, server.url)
    assert rc != 0 and error(err) == "IO Error: ServiceNow's answer to the JWT of secret 'o' has no access_token"
    server.faults({"path": OAUTH, "close_before": True, "times": 9})
    before = len(sent(server, OAUTH))
    rc, _, err = run(jwt + PING_O, server.url)
    assert rc != 0 and error(err) == f"IO Error: ServiceNow request POST {OAUTH} failed: Failed to read connection. {REACH}"
    assert len(sent(server, OAUTH)) == before + 1


BROWSER = Path(__file__).resolve().parents[2] / "scripts" / "test_browser.sh"


@pytest.fixture
def person(server):
    """A login of provider oauth_authorization_code: SQL for the secret, and for the login."""
    port = free_port()
    server.control.post("/__mock/config", json={"redirects": {"mock-public": f"http://localhost:{port}/callback"}, "token_ttl": 1})
    return (f"SET GLOBAL servicenow_login_browser_command = '{BROWSER}'; CREATE SECRET o (TYPE servicenow, PROVIDER oauth_authorization_code, "
            f"INSTANCE '{server.url}', CLIENT_ID 'mock-public', REDIRECT_URI 'http://localhost:{port}/callback'); ")


LOGIN = "SELECT persisted FROM servicenow_login('o'); "


def by_grant(server, grant: str) -> int:
    return sum((r["body"] or "").startswith("grant_type=" + grant) for r in sent(server, OAUTH))


@pytest.mark.parametrize("fault", [
    {"status": 429, "headers": {"Retry-After": "0"}},
    {"status": 503},
    {"status": 400, "body": {"error": "invalid_grant", "error_description": "code expired"}},
])
def test_a_code_is_sent_once_whatever_the_answer(server, run, person, fault):
    server.faults({"path": OAUTH, "times": 9} | fault)
    rc, _, err = run(person + LOGIN, server.url)
    why = "invalid_grant: code expired" if fault["status"] == 400 else "an OAuth error"
    assert rc != 0 and error(err).endswith(f"IO Error: servicenow_login: the instance refused the login of secret 'o' ({why})")
    assert by_grant(server, "authorization_code") == 1


def test_a_code_whose_answer_is_lost_is_not_sent_again(server, run, person):
    server.faults({"path": OAUTH, "close_before": True, "times": 9})
    rc, _, err = run(person + LOGIN, server.url)
    assert rc != 0 and error(err).endswith(f"IO Error: ServiceNow request POST {OAUTH} failed: Failed to read connection. {REACH}")
    assert by_grant(server, "authorization_code") == 1


def test_an_answer_without_tokens_to_a_code(server, run, person):
    server.faults({"path": OAUTH, "status": 200, "body": {"access_token": "abcdefgh"}, "times": 9})
    rc, _, err = run(person + LOGIN, server.url)
    assert rc != 0 and error(err).endswith("IO Error: servicenow_login: the instance's answer for secret 'o' has no refresh_token; check that the OAuth "
                                           "application issues refresh tokens")


@pytest.mark.parametrize("fault, text", [
    ({"status": 503}, "IO Error: servicenow: ServiceNow answered 503 to the refresh of secret 'o'; try again later"),
    ({"status": 502}, "IO Error: servicenow: ServiceNow answered 502 to the refresh of secret 'o'; try again later"),
    ({"status": 504}, "IO Error: servicenow: ServiceNow answered 504 to the refresh of secret 'o'; try again later"),
    ({"status": 500, "text": "oops"}, "IO Error: servicenow: ServiceNow answered 500 to the refresh of secret 'o'; try again later"),
    ({"status": 302}, "IO Error: servicenow: ServiceNow answered 302 to the refresh of secret 'o'; try again later"),
    ({"status": 401, "body": {"error": "invalid_client"}},
     "IO Error: servicenow: the login of secret 'o' expired or was revoked (invalid_client): CALL servicenow_login('o')"),
    ({"status": 200, "text": "<html>Hibernating</html>"}, "IO Error: ServiceNow's answer to the refresh of secret 'o' has no access_token"),
])
def test_a_refresh_that_was_answered_without_tokens_keeps_the_login(server, person, fault, text):
    """Sent once per statement; the next statement works without a new login."""
    server.faults({"path": OAUTH, "skip": 1, "times": 1} | fault)
    r = subprocess.run([os.environ["CLI"], "-unsigned", "-noheader", "-list"], input=session(person + LOGIN + PING_O + "\n" + PING_O, server.url),
                       capture_output=True, text=True, timeout=60, env=os.environ | {"DATAZOO_DISABLE_TELEMETRY": "1", "DUCKDB_AGENT_MODE": "0"})
    assert text in error(r.stderr), r.stderr
    assert r.stdout.split()[-2:] == ["true", "true"], r.stdout
    assert by_grant(server, "authorization_code") == 1 and by_grant(server, "refresh_token") == 2


def test_a_throttled_refresh_ends_after_the_retries(server, run, person):
    server.faults({"path": OAUTH, "skip": 1, "status": 429, "headers": {"Retry-After": "0"}, "times": 9})
    rc, _, err = run("SET servicenow_max_retries = 1;" + person + LOGIN + PING_O, server.url)
    assert rc != 0 and error(err).endswith("IO Error: servicenow: ServiceNow answered 429 to the refresh of secret 'o'; try again later (the instance "
                                           "still limits requests)")
    assert by_grant(server, "refresh_token") == 2


# --- files of a secret ---------------------------------------------------------------------------------------------------------------

def test_a_client_certificate_that_is_gone(tls, run, ca, tmp_path):
    s = tls()
    client = ca.issue_cert("duckdb-client")
    cert, key = tmp_path / "client.crt", tmp_path / "client.key"
    client.cert_chain_pems[0].write_to_path(str(cert))
    client.private_key_pem.write_to_path(str(key))
    pre = f"SET secret_directory = '{tmp_path}'; SET servicenow_ca_cert_file = '{s.ca_file}';"
    rc, _, err = run(f"CREATE PERSISTENT SECRET m (TYPE servicenow, INSTANCE '{s.url}', USERNAME 'admin', PASSWORD 'mockpass', "
                     f"CLIENT_CERT_PATH '{cert}', CLIENT_KEY_PATH '{key}'); SELECT ok FROM servicenow_ping('m');", s.url, pre)
    assert rc == 0, err
    cert.unlink()
    rc, _, err = run("SELECT ok FROM servicenow_ping('m');", s.url, pre)
    assert rc != 0 and f"Invalid Input Error: servicenow: cannot read CLIENT_CERT_PATH '{cert}'" in error(err)
