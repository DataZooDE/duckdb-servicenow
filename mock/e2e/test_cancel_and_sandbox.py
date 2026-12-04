from __future__ import annotations

import signal
import time

from conftest import popen, wait_for

INC = "/api/now/table/incident"


def incident_requests(server) -> int:
    return sum(r["path"] == INC for r in server.requests())


def test_ctrl_c_ends_a_throttled_scan_at_once(server):
    server.faults({"path": INC, "status": 429, "headers": {"Retry-After": "30"}, "times": 1000})
    p = popen("ATTACH '' AS sn (TYPE servicenow, SECRET sn); SELECT count(*) FROM sn.incident;", server.url)
    wait_for(lambda: incident_requests(server) >= 1)
    before = incident_requests(server)
    t0 = time.monotonic()
    p.send_signal(signal.SIGINT)
    p.communicate(timeout=40)
    assert time.monotonic() - t0 < 2.0
    assert incident_requests(server) == before
    assert p.returncode != 0


def test_a_dropped_connection_does_not_lose_the_scan(server, run):
    server.faults({"path": INC, "drop": True, "skip": 1, "times": 2})
    rc, out, err = run("ATTACH '' AS sn (TYPE servicenow, SECRET sn); SET servicenow_page_size = 20; "
                       "SELECT count(*) || ' ' || count(DISTINCT sys_id) FROM sn.incident;", server.url)
    assert rc == 0, err
    assert out.strip().endswith("60 60")


def test_a_dead_connection_says_what_to_do(server, run):
    server.faults({"path": INC, "drop": True, "times": 1000})
    rc, _, err = run("ATTACH '' AS sn (TYPE servicenow, SECRET sn); SET servicenow_max_retries = 1; "
                     "SELECT count(*) FROM sn.incident;", server.url)
    assert rc != 0
    assert "ServiceNow request GET /api/now/table/incident failed after 2 attempts" in err
    assert "servicenow_max_retries" in err


def test_external_access_off_means_no_request(server, run):
    for sql in ("SELECT * FROM servicenow_ping('sn');", "ATTACH '' AS sn (TYPE servicenow, SECRET sn);",
                f"SELECT servicenow_mock_http('GET', '{server.url}/__mock/requests');"):
        rc, _, err = run("SET enable_external_access = false;\n" + sql, server.url)
        assert rc != 0
        assert "enable_external_access" in err
    assert server.requests() == []
    rc, _, err = run("ATTACH '' AS sn (TYPE servicenow, SECRET sn); DESCRIBE sn.incident; "
                     "SET enable_external_access = false; SELECT count(*) FROM sn.incident;", server.url)
    assert rc != 0 and "enable_external_access" in err
    assert incident_requests(server) == 0


def test_a_server_that_echoes_credentials_does_not_leak_them(server, run):
    # the `run` fixture asserts that neither the password nor the Basic value is in the error text
    echo = "denied for admin:mockpass, Authorization: Basic YWRtaW46bW9ja3Bhc3M="
    server.faults({"path": "/api/now/table/sys_db_object", "status": 403, "message": echo, "detail": echo, "times": 1})
    rc, _, err = run("SELECT * FROM servicenow_ping('sn');", server.url)
    assert rc != 0 and "denied for admin:" in err
    server.faults({"path": "/api/now/table/sys_db_object", "status": 403, "body": echo, "times": 1})
    rc, _, err = run("SELECT * FROM servicenow_ping('sn');", server.url)
    assert rc != 0
