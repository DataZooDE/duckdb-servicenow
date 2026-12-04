from __future__ import annotations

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

