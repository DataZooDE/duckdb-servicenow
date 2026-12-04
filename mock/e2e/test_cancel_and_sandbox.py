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


BIG = "/api/now/table/u_synth_big"
PARALLEL = ("ATTACH '' AS sn (TYPE servicenow, SECRET sn); SET servicenow_page_size = 500; SET servicenow_max_streams = 4; "
            "SET servicenow_partition_threshold = 1000; SET threads = 8; ")


def big(server) -> int:
    return sum(r["path"] == BIG for r in server.requests())


def test_ctrl_c_ends_a_throttled_parallel_scan_at_once(server):
    server.synthetic("u_synth_big", 50000)
    server.faults({"path": BIG, "status": 429, "headers": {"Retry-After": "30"}, "skip": 10, "times": 1000})
    p = popen(PARALLEL + "CREATE TABLE t AS SELECT * FROM sn.u_synth_big;", server.url)
    wait_for(lambda: big(server) >= 11)
    time.sleep(0.5)
    before = big(server)
    t0 = time.monotonic()
    p.send_signal(signal.SIGINT)
    p.communicate(timeout=40)
    assert time.monotonic() - t0 < 2.0
    assert big(server) == before
    assert p.returncode != 0


def test_the_pause_an_instance_asks_for_holds_for_every_stream(server, run):
    server.synthetic("u_synth_big", 20000)
    server.faults({"path": BIG, "delay_ms": 100, "times": 1000},
                  {"path": BIG, "status": 429, "headers": {"Retry-After": "2"}, "skip": 8, "times": 1})
    rc, out, err = run(PARALLEL + "SELECT count(*) || ' ' || count(DISTINCT sys_id) FROM sn.u_synth_big;", server.url)
    assert rc == 0, err
    assert out.strip().endswith("20000 20000")
    log = [r for r in server.requests() if r["path"] == BIG]
    at = next(r["ts"] for r in log if r["status"] == 429)
    assert [r for r in log if at + 0.3 < r["ts"] < at + 1.9] == []
    after = [r["active"] for r in log if r["ts"] > at + 1.9]
    assert max(after[:20]) <= 2  # half of the four streams


def test_an_abandoned_limit_returns_soon(server, run):
    server.synthetic("u_synth_big", 50000)
    server.faults({"path": BIG, "delay_ms": 200, "times": 1000})
    t0 = time.monotonic()
    rc, out, err = run(PARALLEL + "SELECT count(*) FROM (SELECT * FROM sn.u_synth_big LIMIT 3000);", server.url)
    assert rc == 0, err
    assert out.strip().endswith("3000")
    assert time.monotonic() - t0 < 5
    assert big(server) <= 14
