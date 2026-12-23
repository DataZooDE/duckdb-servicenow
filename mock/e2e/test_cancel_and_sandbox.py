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
    # half of the four streams at first; one refusal alone is soon forgiven
    assert max(after[:2]) <= 2 and max(after[:20]) == 4


def test_an_abandoned_limit_returns_soon(server, run):
    server.synthetic("u_synth_big", 50000)
    server.faults({"path": BIG, "delay_ms": 200, "times": 1000},
                  {"path": BIG, "status": 429, "headers": {"Retry-After": "30"}, "skip": 5, "times": 1})
    t0 = time.monotonic()
    rc, out, err = run(PARALLEL + "SELECT count(*) FROM (SELECT * FROM sn.u_synth_big LIMIT 3000);", server.url)
    assert rc == 0, err
    assert out.strip().endswith("3000")
    assert time.monotonic() - t0 < 5
    assert big(server) <= 14


def test_a_stalled_request_holds_up_neither_ctrl_c_nor_the_error_of_another_stream(server, run):
    server.synthetic("u_synth_big", 20000)
    server.faults({"path": BIG, "delay_ms": 20000, "skip": 4, "times": 1},
                  {"path": BIG, "status": 403, "message": "No more for you", "skip": 8, "times": 1})
    t0 = time.monotonic()
    rc, _, err = run(PARALLEL + "SELECT count(*) FROM sn.u_synth_big;", server.url)
    assert rc != 0 and "No more for you" in err
    assert time.monotonic() - t0 < 8
    server.faults({"path": BIG, "delay_ms": 20000, "times": 1})
    n = big(server)
    p = popen(PARALLEL + "SELECT count(*) FROM sn.u_synth_big;", server.url)
    wait_for(lambda: big(server) > n)
    time.sleep(0.3)
    t0 = time.monotonic()
    p.send_signal(signal.SIGINT)
    p.communicate(timeout=40)
    assert time.monotonic() - t0 < 2.0
    assert p.returncode != 0


def test_waiting_for_other_scans_is_not_a_slow_instance(server, run):
    """Four scans share four streams: each page waits for a permit much longer than it takes."""
    server.synthetic("u_synth_big", 25000)
    server.faults({"path": BIG, "delay_ms": 150, "times": 10000})
    union = " UNION ALL ".join(["SELECT sys_id FROM sn.u_synth_big"] * 4)
    rc, out, err = run(PARALLEL + f"SET threads = 16; SELECT count(*) FROM ({union});", server.url,
                       env={"SERVICENOW_SLOW_PAGE_MS": "100"})
    assert rc == 0, err
    assert out.strip().endswith("100000")
    active = [r["active"] for r in server.requests() if r["path"] == BIG]
    middle = active[len(active) // 2:-20]
    # a limit that was halved once allows 2 at most; how close to 4 it gets depends on how busy the machine is
    assert max(active) == 4 and sum(middle) / len(middle) > 2


def test_an_instance_that_gets_slow_is_asked_for_less(server, run):
    """Slow is three times the first page, which takes 50 ms here and well over 100 on a busy machine: hence a whole second."""
    server.synthetic("u_synth_big", 15000)
    server.faults({"path": BIG, "delay_ms": 50, "times": 10000}, {"path": BIG, "delay_ms": 1000, "skip": 12, "times": 10000})
    rc, out, err = run(PARALLEL + "SELECT count(*) FROM sn.u_synth_big;", server.url, env={"SERVICENOW_SLOW_PAGE_MS": "100"})
    assert rc == 0, err
    assert out.strip().endswith("15000")
    active = [r["active"] for r in server.requests() if r["path"] == BIG]
    assert max(active[:12]) == 4 and max(active[-8:]) <= 2


def test_a_pause_is_not_mistaken_for_a_large_table(server, run):
    server.synthetic("u_synth_big", 5000)
    server.faults({"path": BIG, "status": 429, "headers": {"Retry-After": "5"}, "times": 1},
                  {"path": BIG, "delay_ms": 100, "times": 1000})
    rc, out, err = run("ATTACH '' AS sn (TYPE servicenow, SECRET sn); SET servicenow_page_size = 500; "
                       "SELECT count(*) FROM sn.u_synth_big;", server.url)
    assert rc == 0, err
    assert out.strip().endswith("5000")
    assert max(r["active"] for r in server.requests() if r["path"] == BIG) == 1


def test_pages_have_a_byte_limit(server, run):
    server.synthetic("u_synth_big", 12000, wide=1000)
    rc, out, err = run("ATTACH '' AS sn (TYPE servicenow, SECRET sn); "
                       "SELECT count(*) || ' ' || count(DISTINCT sys_id) || ' ' || sum(length(u_name)) FROM sn.u_synth_big;",
                       server.url, env={"SERVICENOW_MAX_PAGE_BYTES": "3000000"})
    assert rc == 0, err
    assert out.strip().endswith("12000 12000 12000000")
    assert [int(r["args"]["sysparm_limit"]) for r in server.requests() if r["path"] == BIG][:4] == [10000, 5000, 2500, 2500]
    rc, _, err = run("ATTACH '' AS sn (TYPE servicenow, SECRET sn); SELECT u_name FROM sn.u_synth_big;",
                     server.url, env={"SERVICENOW_MAX_PAGE_BYTES": "500"})
    assert rc != 0 and "longer than 500 bytes" in err and "fewer columns" in err


def test_ctrl_c_ends_a_mirror_run_and_leaves_its_target(server, run, tmp_path):
    lake = tmp_path / "lake.duckdb"
    setup = f"ATTACH '' AS sn (TYPE servicenow, SECRET sn); ATTACH '{lake}' AS lake; "
    rc, _, err = run(setup + "CALL servicenow_sync('sn', 'incident', target := 'lake.main.incident', deletes := 'none');", server.url)
    assert rc == 0, err
    server.faults({"path": INC, "status": 429, "headers": {"Retry-After": "30"}, "times": 1000})
    before = incident_requests(server)
    p = popen(setup + "CALL servicenow_sync('sn', 'incident', target := 'lake.main.incident', deletes := 'none', full := true);",
              server.url)
    wait_for(lambda: incident_requests(server) > before)
    t0 = time.monotonic()
    p.send_signal(signal.SIGINT)
    p.communicate(timeout=40)
    assert time.monotonic() - t0 < 3.0
    assert p.returncode != 0
    server.faults()
    rc, out, err = run(f"ATTACH '{lake}' AS lake; SELECT (SELECT count(*) FROM lake.main.incident) || ' ' || "
                       "(SELECT committed FROM lake._servicenow.sync_runs ORDER BY started DESC LIMIT 1) || ' ' || "
                       "(SELECT running_since IS NULL FROM lake._servicenow.sync_state);", server.url)
    assert rc == 0, err
    assert out.strip().endswith("60 false true")  # unchanged, logged as not committed, the target free again
