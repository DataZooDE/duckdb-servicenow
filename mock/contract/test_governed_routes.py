"""What the import_set and ire write routes rest on (A-17, A-18; docs/design/phase-10-mirror-governed-writes.md §6).

Needs the objects of design §5 on the instance (staging table u_imp_duckdb_incident with its transform map, the data source DuckDB);
skipped where they are missing. Only tagged incidents and CIs named duckdb-sn-test-* are created, and deleted again."""

from __future__ import annotations

import base64
import json
import secrets

import pytest

STAGING = "/api/now/import/u_imp_duckdb_incident"
TAG = "duckdb-sn-test:governed-"


def _exists(client, table: str) -> bool:
    r = client.get("/api/now/table/sys_db_object", params={"sysparm_query": f"name={table}", "sysparm_fields": "name"})
    return r.status_code == 200 and bool(r.json()["result"])


@pytest.fixture
def staging(client):
    if not _exists(client, "u_imp_duckdb_incident"):
        pytest.skip("the staging table u_imp_duckdb_incident is not set up on this instance (design §5)")
    tag = TAG + secrets.token_hex(4)
    yield tag
    for table, field in (("incident", "correlation_id"), ("u_imp_duckdb_incident", "u_correlation_id")):
        r = client.get(f"/api/now/table/{table}", params={"sysparm_query": f"{field}={tag}", "sysparm_fields": "sys_id"})
        for row in r.json().get("result", []):
            client.delete(f"/api/now/table/{table}/{row['sys_id']}")


@pytest.fixture
def cis(client):
    names: list[str] = []
    yield names
    for name in names:
        r = client.get("/api/now/table/cmdb_ci", params={"sysparm_query": f"name={name}", "sysparm_fields": "sys_id,sys_class_name"})
        for row in r.json().get("result", []):
            client.delete(f"/api/now/table/{row['sys_class_name']}/{row['sys_id']}")


def _sub(i: str, url: str, payload: dict) -> dict:
    return {"id": i, "method": "POST", "url": url,
            "headers": [{"name": "Content-Type", "value": "application/json"}, {"name": "Accept", "value": "application/json"}],
            "body": base64.b64encode(json.dumps(payload).encode()).decode()}


@pytest.mark.assumption("A-17")
def test_import_set_transforms_at_once_and_coalesces(client, staging, observe):
    row = {"u_correlation_id": staging, "u_short_description": "contract: import set"}
    r = client.post(STAGING, json=row)
    assert r.status_code == 201, r.text[:300]
    body = r.json()
    observe("A-17.import.keys", sorted(body.keys()))
    [res] = body["result"]
    observe("A-17.import.result_keys", sorted(k for k in res if k != "record_link"))
    assert res["status"] == "inserted" and res["table"] == "incident"
    first = res["sys_id"]
    [res] = client.post(STAGING, json=row | {"u_short_description": "contract: again"}).json()["result"]
    assert res["status"] == "updated" and res["sys_id"] == first


@pytest.mark.assumption("A-17")
def test_import_set_through_the_batch_api(client, staging, observe):
    r = client.post("/api/now/v1/batch", json={"batch_request_id": "g1", "rest_requests": [
        _sub("1", "/api/now/import/u_imp_duckdb_incident", {"u_correlation_id": staging, "u_short_description": "contract: batch"})]})
    assert r.status_code == 200
    served = r.json()["serviced_requests"]
    observe("A-17.batch.status", served[0]["status_code"] if served else None)
    assert served and served[0]["status_code"] == 201
    [res] = json.loads(base64.b64decode(served[0]["body"]))["result"]
    assert res["status"] == "inserted"


@pytest.mark.assumption("A-18")
def test_ire_inserts_then_reports_no_change_and_updates(client, cis, observe):
    name = "duckdb-sn-test-" + secrets.token_hex(4)
    cis.append(name)
    item = {"className": "cmdb_ci_computer", "values": {"name": name, "serial_number": name.upper(), "ram": "8192"}}

    def send(payload):
        r = client.post("/api/now/identifyreconcile", params={"sysparm_data_source": "ServiceNow"}, json={"items": [payload]})
        assert r.status_code == 200, r.text[:300]
        return r.json()["result"]["items"][0]

    res = send(item)
    observe("A-18.item_keys", sorted(res.keys()))
    assert res["operation"] == "INSERT" and not res.get("errors")
    sys_id = res["sysId"]
    assert send(item)["operation"] in ("NO_CHANGE", "UPDATE")
    item["values"]["ram"] = "16384"
    res = send(item)
    assert res["operation"] == "UPDATE" and res["sysId"] == sys_id
    # by sys_id only, without the identifying fields: what does IRE do? (decides whether UPDATE may use this route)
    res = send({"className": "cmdb_ci_computer", "values": {"sys_id": sys_id, "ram": "4096"}})
    observe("A-18.update_by_sys_id", {"operation": res.get("operation"), "same": res.get("sysId") == sys_id,
                                      "errors": [e.get("error") for e in res.get("errors") or []]})


@pytest.mark.assumption("A-18")
def test_ire_without_identifiers_is_an_error(client, observe):
    r = client.post("/api/now/identifyreconcile", params={"sysparm_data_source": "ServiceNow"},
                    json={"items": [{"className": "cmdb_ci_computer", "values": {"ram": "1"}}]})
    assert r.status_code == 200, r.text[:300]
    [res] = r.json()["result"]["items"]
    observe("A-18.missing_identifiers", [e.get("error") for e in res.get("errors") or []])
    assert res.get("errors")


@pytest.mark.assumption("A-18")
def test_ire_through_the_batch_api(client, cis, observe):
    name = "duckdb-sn-test-" + secrets.token_hex(4)
    cis.append(name)
    r = client.post("/api/now/v1/batch", json={"batch_request_id": "g2", "rest_requests": [
        _sub("1", "/api/now/identifyreconcile?sysparm_data_source=ServiceNow",
             {"items": [{"className": "cmdb_ci_computer", "values": {"name": name}}]})]})
    assert r.status_code == 200
    served = r.json()["serviced_requests"]
    observe("A-18.batch.status", served[0]["status_code"] if served else None)
    assert served and served[0]["status_code"] == 200
