from __future__ import annotations

import socket
import ssl
import threading
import time

INC = "/api/now/table/incident"
Q = "ATTACH '' AS sn (TYPE servicenow, SECRET sn); SELECT count(*) FROM sn.incident;"


def api(server) -> list[dict]:
    return [r for r in server.requests() if r["path"].startswith("/api/")]


def test_a_session_reuses_its_connection(server, run):
    rc, _, err = run(Q, server.url)
    assert rc == 0, err
    log = api(server)
    assert len(log) > 3 and len({r["conn"] for r in log}) == 1


def test_no_cookie_is_ever_sent(server, run):
    """Requests that share a session are processed one after the other by an instance."""
    run(Q, server.url)
    assert [r["cookie"] for r in api(server) if r["cookie"]] == []


def test_a_connection_the_server_closed_is_replaced_at_once(server, run):
    server.faults({"path": "/api/now/table/sys_dictionary", "close_after": True, "times": 1})
    rc, out, err = run("SET servicenow_max_retries = 0; " + Q, server.url)
    assert rc == 0, err
    assert out.strip().endswith("60")
    assert len({r["conn"] for r in api(server)}) == 2


def test_two_users_never_share_a_connection(server, run):
    other = (f"CREATE SECRET o (TYPE servicenow, PROVIDER oauth_client_credentials, INSTANCE '{server.url}', "
             "CLIENT_ID 'mock-client', CLIENT_SECRET 'mock-secret');")
    rc, _, err = run(Q + other + "ATTACH '' AS sn2 (TYPE servicenow, SECRET o); SELECT count(*) FROM sn2.incident; "
                     "SELECT count(*) FROM sn.incident;", server.url)
    assert rc == 0, err
    log = api(server)
    split = next(i for i, r in enumerate(log) if r["conn"] != log[0]["conn"])
    second = log[split]["conn"]
    assert {r["conn"] for r in log} == {log[0]["conn"], second}
    assert log[-1]["conn"] == log[0]["conn"]


def test_a_changed_ca_is_used_at_once(tls, run):
    s = tls()
    rc, _, err = run(f"SELECT ok FROM servicenow_ping('sn'); SET servicenow_ca_cert_file = '/nonexistent.pem'; "
                     "SELECT ok FROM servicenow_ping('sn');", s.url, f"SET servicenow_ca_cert_file = '{s.ca_file}';")
    assert rc != 0 and "SSL" in err



def test_a_connection_that_closes_without_an_answer_is_replaced_at_once(server, run):
    server.faults({"path": "/api/now/table/sys_dictionary", "close_before": True, "times": 1})
    rc, out, err = run("SET servicenow_max_retries = 0; " + Q, server.url)
    assert rc == 0, err
    assert out.strip().endswith("60")


def test_a_slow_answer_is_not_asked_for_twice(server, run):
    """A time-out on a reused connection is a time-out, not a closed idle connection."""
    server.faults({"path": "/api/now/table/sys_db_object", "skip": 2, "delay_ms": 30000, "times": 100})
    t0 = time.monotonic()
    rc, _, err = run("ATTACH '' AS sn (TYPE servicenow, SECRET sn); SELECT * FROM sn.incidnet;", server.url)
    took = time.monotonic() - t0
    assert rc != 0 and "does not exist" in err and '"incident"' not in err and "sn." not in err
    assert 4 < took < 8
    assert sum(r["path"].endswith("/sys_db_object") for r in server.requests()) == 3


class DeadPeer:
    """Answers the first TLS request properly, then neither reads nor closes: a VPN that went away."""

    def __init__(self, ca) -> None:
        self.ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ca.issue_cert("localhost").configure_cert(self.ctx)
        self.sock = socket.create_server(("127.0.0.1", 0))
        self.port = self.sock.getsockname()[1]
        self.held = []
        threading.Thread(target=self._serve, daemon=True).start()

    def _serve(self) -> None:
        while True:
            raw, _ = self.sock.accept()
            c = self.ctx.wrap_socket(raw, server_side=True)
            while b"\r\n\r\n" not in c.recv(65536):
                pass
            body = b'{"result": []}'
            c.sendall(b"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: %d\r\n\r\n" % len(body) + body)
            self.held.append(c)


def test_a_dead_peer_blocks_nobody_when_its_connection_expires(server, run, ca, tmp_path):
    peer = DeadPeer(ca)
    pem = tmp_path / "ca.pem"
    ca.cert_pem.write_to_path(str(pem))
    sql = (f"SET servicenow_ca_cert_file = '{pem}'; CREATE SECRET dead (TYPE servicenow, INSTANCE 'https://localhost:{peer.port}', "
           "USERNAME 'u', PASSWORD 'pppp'); SELECT ok FROM servicenow_ping('dead'); "
           "SELECT ok FROM servicenow_ping('sn'); SELECT ok FROM servicenow_ping('sn');")
    server.faults({"path": "/api/now/table/sys_db_object", "delay_ms": 1500, "times": 1})  # lets the other one expire
    t0 = time.monotonic()
    rc, _, err = run(sql, server.url, env={"SERVICENOW_POOL_IDLE_MS": "1000"})
    assert rc == 0, err
    assert time.monotonic() - t0 < 6


def test_a_page_that_times_out_is_halved(server, run):
    """The connection breaks after more than ten seconds: the same page again would only take as long again."""
    server.faults({"path": "/api/now/table/incident", "delay_ms": 10500, "close_before": True, "times": 1})
    rc, out, err = run(Q, server.url)
    assert rc == 0, err
    assert out.strip().endswith("60")
    limits = [int(r["args"]["sysparm_limit"]) for r in server.requests() if r["path"].endswith("/incident")]
    assert limits[:2] == [10000, 5000]


def test_parallel_streams_renew_a_rejected_token_once(server, run):
    server.synthetic("u_synth_big", 20000)
    server.faults({"path": "/api/now/table/u_synth_big", "delay_ms": 200, "times": 1000},
                  {"path": "/api/now/table/u_synth_big", "status": 401, "skip": 5, "times": 4},
                  {"path": "/oauth_token.do", "delay_ms": 300, "times": 10})
    rc, out, err = run(
        f"CREATE SECRET o (TYPE servicenow, PROVIDER oauth_client_credentials, INSTANCE '{server.url}', "
        "CLIENT_ID 'mock-client', CLIENT_SECRET 'mock-secret'); ATTACH '' AS sn (TYPE servicenow, SECRET o); "
        "SET threads = 8; SET servicenow_max_streams = 4; SET servicenow_partition_threshold = 0; SET servicenow_page_size = 500; "
        "SELECT count(*) || ' ' || count(DISTINCT sys_id) FROM sn.u_synth_big;", server.url)
    assert rc == 0, err
    assert out.strip().endswith("20000 20000")
    assert sum(r["path"] == "/oauth_token.do" for r in server.requests()) == 2


def test_a_gateway_time_out_of_the_login_is_not_about_the_page(server, run):
    server.faults({"path": "/oauth_token.do", "status": 504, "times": 2})
    rc, out, err = run(
        f"CREATE SECRET o (TYPE servicenow, PROVIDER oauth_client_credentials, INSTANCE '{server.url}', "
        "CLIENT_ID 'mock-client', CLIENT_SECRET 'mock-secret'); ATTACH '' AS sn (TYPE servicenow, SECRET o); "
        "SELECT count(*) FROM sn.incident;", server.url)
    assert rc == 0, err
    assert {r["args"]["sysparm_limit"] for r in server.requests() if r["path"].endswith("/incident")} == {"10000"}
