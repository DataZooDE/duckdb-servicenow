"""Aggregate (stats) API and Batch API."""

import base64
import json

import pytest

T = "/api/now/table"
S = "/api/now/stats"


def incidents(client):
    return client.get(f"{T}/incident", params={"sysparm_limit": 10000, "sysparm_exclude_reference_link": "true",
                                               "sysparm_fields": "priority,state,assignment_group,active"}).json()["result"]


@pytest.mark.assumption("A-16")
def test_stats_count_and_numeric_aggregates(client):
    rows = incidents(client)
    r = client.get(f"{S}/incident", params={"sysparm_count": "true", "sysparm_sum_fields": "priority",
                                            "sysparm_min_fields": "priority", "sysparm_max_fields": "priority",
                                            "sysparm_avg_fields": "priority"})
    assert r.status_code == 200
    st = r.json()["result"]["stats"]
    pr = [int(x["priority"]) for x in rows]
    assert st["count"] == str(len(rows))
    assert st["sum"]["priority"] == str(sum(pr))
    assert st["min"]["priority"] == str(min(pr)) and st["max"]["priority"] == str(max(pr))
    assert abs(float(st["avg"]["priority"]) - sum(pr) / len(pr)) < 1e-3


@pytest.mark.assumption("A-16")
def test_stats_group_by_with_query_and_having(client):
    rows = [x for x in incidents(client) if x["active"] == "true"]
    r = client.get(f"{S}/incident", params={"sysparm_query": "active=true", "sysparm_count": "true",
                                            "sysparm_group_by": "priority"})
    groups = r.json()["result"]
    got = {g["groupby_fields"][0]["value"]: int(g["stats"]["count"]) for g in groups}
    expected = {}
    for x in rows:
        expected[x["priority"]] = expected.get(x["priority"], 0) + 1
    assert got == expected
    r = client.get(f"{S}/incident", params={"sysparm_query": "active=true", "sysparm_count": "true",
                                            "sysparm_group_by": "priority", "sysparm_having": "count^*^>^3"})
    assert {g["groupby_fields"][0]["value"] for g in r.json()["result"]} == {k for k, v in expected.items() if v > 3}


def test_stats_group_by_reference_with_display(client):
    r = client.get(f"{S}/incident", params={"sysparm_count": "true", "sysparm_group_by": "assignment_group",
                                            "sysparm_display_value": "true"})
    g = r.json()["result"][0]["groupby_fields"][0]
    assert g["field"] == "assignment_group" and len(g["value"]) == 32 and g["display_value"]


def test_stats_unknown_table_and_field(client):
    assert client.get(f"{S}/nope", params={"sysparm_count": "true"}).status_code == 400
    assert client.get(f"{S}/incident", params={"sysparm_sum_fields": "nope"}).status_code == 400


def _b64(obj):
    return base64.b64encode(json.dumps(obj).encode()).decode()


@pytest.mark.assumption("A-17")
def test_batch_runs_each_request_independently(client):
    inc = client.get(f"{T}/incident", params={"sysparm_limit": 1}).json()["result"][0]
    hdrs = [{"name": "Content-Type", "value": "application/json"}, {"name": "Accept", "value": "application/json"}]
    req = {"batch_request_id": "b1", "rest_requests": [
        {"id": "1", "method": "POST", "url": "/api/now/table/incident", "headers": hdrs,
         "body": _b64({"short_description": "via batch"})},
        {"id": "2", "method": "PATCH", "url": f"/api/now/table/incident/{'0' * 32}", "headers": hdrs,
         "body": _b64({"state": "2"})},
        {"id": "3", "method": "PATCH", "url": f"/api/now/table/incident/{inc['sys_id']}", "headers": hdrs,
         "body": _b64({"state": "3"})},
    ]}
    r = client.post("/api/now/v1/batch", json=req)
    assert r.status_code == 200
    out = r.json()
    assert out["batch_request_id"] == "b1" and out["unserviced_requests"] == []
    by_id = {s["id"]: s for s in out["serviced_requests"]}
    assert by_id["1"]["status_code"] == 201 and by_id["2"]["status_code"] == 404 and by_id["3"]["status_code"] == 200
    created = json.loads(base64.b64decode(by_id["1"]["body"]))["result"]
    assert created["short_description"] == "via batch"
    # not transactional: request 3 applied although request 2 failed
    assert client.get(f"{T}/incident/{inc['sys_id']}").json()["result"]["state"] == "3"


def test_batch_requires_auth(anon):
    assert anon.post("/api/now/v1/batch", json={"batch_request_id": "x", "rest_requests": []}).status_code == 401
