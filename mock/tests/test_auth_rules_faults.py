"""OAuth token endpoint, business-rule aborts, ACLs, fault injection, synthetic scale tables."""

import time

import httpx
import pytest

T = "/api/now/table"


def token(base_url, **form):
    return httpx.post(f"{base_url}/oauth_token.do", data=form)


@pytest.mark.assumption("A-21")
def test_password_grant_issues_bearer_token(base_url):
    r = token(base_url, grant_type="password", client_id="mock-client", client_secret="mock-secret",
              username="admin", password="mockpass")
    assert r.status_code == 200
    tok = r.json()
    assert tok["token_type"] == "Bearer" and int(tok["expires_in"]) > 0 and tok["refresh_token"]
    r = httpx.get(f"{base_url}{T}/incident", params={"sysparm_limit": 1},
                  headers={"Authorization": f"Bearer {tok['access_token']}"})
    assert r.status_code == 200


@pytest.mark.assumption("A-21")
def test_client_credentials_and_refresh(base_url):
    r = token(base_url, grant_type="client_credentials", client_id="mock-client", client_secret="mock-secret")
    assert r.status_code == 200
    first = r.json()
    r = token(base_url, grant_type="refresh_token", client_id="mock-client", client_secret="mock-secret",
              refresh_token=first["refresh_token"])
    assert r.status_code == 200 and r.json()["access_token"] != first["access_token"]


def test_bad_client_secret_is_401(base_url):
    r = token(base_url, grant_type="client_credentials", client_id="mock-client", client_secret="wrong")
    assert r.status_code == 401 and r.json()["error"] == "access_denied"


def test_expired_token_is_401(base_url):
    httpx.post(f"{base_url}/__mock/config", json={"token_ttl": 1}).raise_for_status()
    tok = token(base_url, grant_type="client_credentials", client_id="mock-client",
                client_secret="mock-secret").json()["access_token"]
    time.sleep(1.2)
    r = httpx.get(f"{base_url}{T}/incident", headers={"Authorization": f"Bearer {tok}"})
    assert r.status_code == 401


def test_business_rule_abort_rejects_matching_write(client, base_url):
    httpx.post(f"{base_url}/__mock/rules", json=[{
        "table": "incident", "operations": ["insert", "update"], "condition": "short_descriptionLIKEforbidden",
        "message": "Short description contains a forbidden word"}]).raise_for_status()
    r = client.post(f"{T}/incident", json={"short_description": "this is forbidden"})
    assert r.status_code == 403
    assert r.json()["error"]["message"] == "Operation Failed"
    assert "forbidden word" in r.json()["error"]["detail"]
    n = client.get(f"{T}/incident", params={"sysparm_query": "short_descriptionLIKEforbidden"}).json()["result"]
    assert n == []  # nothing persisted
    assert client.post(f"{T}/incident", json={"short_description": "fine"}).status_code == 201
    inc = client.get(f"{T}/incident", params={"sysparm_limit": 1}).json()["result"][0]
    r = client.patch(f"{T}/incident/{inc['sys_id']}", json={"short_description": "forbidden now"})
    assert r.status_code == 403
    assert client.get(f"{T}/incident/{inc['sys_id']}").json()["result"]["short_description"] == inc["short_description"]


def test_business_rule_may_overwrite_a_written_value(client, base_url):
    """As incident's priority lookup: the write succeeds, and the record holds another value than the one sent."""
    httpx.post(f"{base_url}/__mock/rules", json=[{
        "table": "incident", "operations": ["insert", "update"], "condition": "correlation_id=calc",
        "set": {"priority": "4"}}]).raise_for_status()
    r = client.post(f"{T}/incident", json={"short_description": "x", "correlation_id": "calc", "priority": "1"},
                    params={"sysparm_fields": "sys_id,priority"})
    assert r.status_code == 201
    assert r.json()["result"]["priority"] == "4"
    sys_id = r.json()["result"]["sys_id"]
    r = client.patch(f"{T}/incident/{sys_id}", json={"priority": "2"}, params={"sysparm_fields": "sys_id,priority"})
    assert r.status_code == 200 and r.json()["result"]["priority"] == "4"
    other = client.post(f"{T}/incident", json={"short_description": "y", "priority": "1"}).json()["result"]
    assert other["priority"] == "1"


def test_acl_denies_operation(client, base_url):
    httpx.post(f"{base_url}/__mock/acls", json=[{"table": "incident", "operations": ["delete"]}]).raise_for_status()
    inc = client.get(f"{T}/incident", params={"sysparm_limit": 1}).json()["result"][0]
    r = client.delete(f"{T}/incident/{inc['sys_id']}")
    assert r.status_code == 403 and r.json()["error"]["message"] == "User Not Authorized"


@pytest.mark.assumption("A-23")
def test_fault_429_with_retry_after_then_recovers(client, base_url):
    httpx.post(f"{base_url}/__mock/faults", json=[{"path": "/api/now/table/incident", "status": 429, "times": 2,
                                                   "headers": {"Retry-After": "1", "X-RateLimit-Limit": "100"}}]).raise_for_status()
    codes = [client.get(f"{T}/incident", params={"sysparm_limit": 1}) for _ in range(3)]
    assert [r.status_code for r in codes] == [429, 429, 200]
    assert codes[0].headers["Retry-After"] == "1"
    assert codes[0].json()["status"] == "failure"


def test_fault_503_only_matching_method(client, base_url):
    httpx.post(f"{base_url}/__mock/faults", json=[{"path": "/api/now/table/incident", "method": "POST",
                                                   "status": 503, "times": 1}]).raise_for_status()
    assert client.get(f"{T}/incident", params={"sysparm_limit": 1}).status_code == 200
    assert client.post(f"{T}/incident", json={"short_description": "x"}).status_code == 503


def test_fault_delay(client, base_url):
    httpx.post(f"{base_url}/__mock/faults", json=[{"path": "/api/now/table/incident", "delay_ms": 300, "times": 1}]).raise_for_status()
    t0 = time.monotonic()
    assert client.get(f"{T}/incident", params={"sysparm_limit": 1}).status_code == 200
    assert time.monotonic() - t0 >= 0.3


def test_fault_drop_after_apply_loses_response_but_keeps_write(client, base_url):
    httpx.post(f"{base_url}/__mock/faults", json=[{"path": "/api/now/table/incident", "method": "POST",
                                                   "drop": True, "apply": True, "times": 1}]).raise_for_status()
    with pytest.raises(httpx.TransportError):
        client.post(f"{T}/incident", json={"short_description": "lost response"})
    rows = client.get(f"{T}/incident", params={"sysparm_query": "short_description=lost response"}).json()["result"]
    assert len(rows) == 1


def test_request_log_has_status(client, base_url):
    httpx.delete(f"{base_url}/__mock/requests")
    client.get(f"{T}/incident/{'0' * 32}")
    assert httpx.get(f"{base_url}/__mock/requests").json()[-1]["status"] == 404


@pytest.mark.assumption("A-12")
def test_synthetic_table_large_and_skewed(client, base_url):
    r = httpx.post(f"{base_url}/__mock/synthetic", json={"name": "u_synth_big", "rows": 200000}, timeout=120)
    assert r.status_code == 200
    resp = client.get(f"{T}/u_synth_big", params={"sysparm_limit": 1})
    assert int(resp.headers["X-Total-Count"]) == 200000
    httpx.post(f"{base_url}/__mock/synthetic", json={"name": "u_synth_skew", "rows": 10000, "skew": 0.9}).raise_for_status()
    rows = client.get(f"{T}/u_synth_skew", params={"sysparm_fields": "sys_id", "sysparm_limit": 10000}).json()["result"]
    assert sum(r["sys_id"].startswith("0000") for r in rows) >= 8500
    meta = client.get(f"{T}/sys_db_object", params={"sysparm_query": "name=u_synth_big"}).json()["result"]
    assert len(meta) == 1


def test_fault_corrupt_rewrites_field_values_in_results(client, base_url):
    httpx.post(f"{base_url}/__mock/faults", json=[{"path": "/api/now/table/incident", "times": 1,
                                                   "corrupt": {"opened_at": "not a date"}}]).raise_for_status()
    raw = client.get(f"{T}/incident", params={"sysparm_limit": 2, "sysparm_fields": "number,opened_at"}).json()
    assert [r["opened_at"] for r in raw["result"]] == ["not a date", "not a date"]
    assert raw["result"][0]["number"].startswith("INC")
    both = client.get(f"{T}/incident", params={"sysparm_limit": 1, "sysparm_display_value": "all"}).json()
    assert both["result"][0]["opened_at"]["value"] != "not a date"  # times: 1 used up
    httpx.post(f"{base_url}/__mock/faults", json=[{"path": "/api/now/table/incident", "times": 1,
                                                   "corrupt": {"opened_at": "x"}}]).raise_for_status()
    both = client.get(f"{T}/incident", params={"sysparm_limit": 1, "sysparm_display_value": "all"}).json()
    assert both["result"][0]["opened_at"]["value"] == "x"


def test_delay_combines_with_other_faults(client):
    import time
    client.post("/__mock/faults", json=[{"path": "/api/now/table", "delay_ms": 120, "times": 1000},
                                        {"path": "/api/now/table", "status": 429, "times": 1}])
    t0 = time.monotonic()
    first = client.get("/api/now/table/incident", params={"sysparm_limit": 1})
    second = client.get("/api/now/table/incident", params={"sysparm_limit": 1})
    assert (first.status_code, second.status_code) == (429, 200)
    assert time.monotonic() - t0 >= 0.24


def test_fault_counts_hold_under_concurrency(client, base_url):
    from concurrent.futures import ThreadPoolExecutor
    client.post("/__mock/faults", json=[{"path": "/api/now/table", "status": 503, "times": 20}])

    def get(_):
        return httpx.get(f"{base_url}/api/now/table/incident", params={"sysparm_limit": 1}, auth=("admin", "mockpass"),
                         timeout=30).status_code
    with ThreadPoolExecutor(16) as pool:
        codes = list(pool.map(get, range(60)))
    assert codes.count(503) == 20
