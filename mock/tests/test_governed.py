"""Import Set API (transform maps) and IRE API, as an instance answers them (A-17, A-18)."""

from __future__ import annotations

T = "/api/now/table"


def test_import_set_inserts_then_updates_by_coalesce(client):
    row = {"u_correlation_id": "PO-1", "u_short_description": "Delivery delayed", "u_caller": "Anna Schmidt", "u_urgency": "2"}
    r = client.post("/api/now/import/u_imp_duckdb_incident", json=row)
    assert r.status_code == 201, r.text
    body = r.json()
    assert body["staging_table"] == "u_imp_duckdb_incident" and body["import_set"].startswith("ISET")
    [res] = body["result"]
    assert res["transform_map"] == "DuckDB incident" and res["table"] == "incident" and res["status"] == "inserted"
    inc = client.get(f"{T}/incident/{res['sys_id']}", params={"sysparm_display_value": "true"}).json()["result"]
    assert inc["correlation_id"] == "PO-1" and inc["caller_id"]["display_value"] == "Anna Schmidt" and inc["urgency"] == "2 - Medium"
    assert res["display_value"] == inc["number"]
    r = client.post("/api/now/import/u_imp_duckdb_incident", json=row | {"u_short_description": "Delivered"})
    [res2] = r.json()["result"]
    assert res2["status"] == "updated" and res2["sys_id"] == res["sys_id"]
    staged = client.get(f"{T}/u_imp_duckdb_incident", params={"sysparm_query": "u_correlation_id=PO-1"}).json()["result"]
    assert len(staged) == 2 and {s["sys_import_state"] for s in staged} == {"processed"}
    assert {s["sys_target_sys_id"] for s in staged} == {res["sys_id"]}


def test_import_set_reports_errors_per_transform(client, base_url):
    import httpx
    httpx.post(f"{base_url}/__mock/rules", json=[{"table": "incident", "operations": ["insert"], "condition": "short_descriptionLIKEforbidden",
                                                  "message": "Forbidden word"}]).raise_for_status()
    r = client.post("/api/now/import/u_imp_duckdb_incident", json={"u_correlation_id": "PO-2", "u_short_description": "forbidden"})
    assert r.status_code == 201
    [res] = r.json()["result"]
    assert res["status"] == "error" and "Forbidden word" in res["error_message"]
    r = client.post("/api/now/import/u_imp_duckdb_incident", json={"u_correlation_id": "PO-3", "u_short_description": "x",
                                                                   "u_caller": "Nobody Atall"})
    [res] = r.json()["result"]
    assert res["status"] == "inserted"  # a reference that does not resolve is left empty, as a field map does


def test_import_set_needs_a_staging_table(client):
    r = client.post("/api/now/import/incident", json={"short_description": "x"})
    assert r.status_code == 400


def test_ire_inserts_identifies_and_reports_no_change(client):
    item = {"className": "cmdb_ci_computer", "values": {"name": "duckdb-sn-test-pc1", "serial_number": "SN-1", "ram": "8192"}}
    r = client.post("/api/now/identifyreconcile", params={"sysparm_data_source": "ServiceNow"}, json={"items": [item]})
    assert r.status_code == 200, r.text
    [res] = r.json()["result"]["items"]
    assert res["operation"] == "INSERT" and res["className"] == "cmdb_ci_computer" and not res.get("errors")
    sys_id = res["sysId"]
    [res] = client.post("/api/now/identifyreconcile", params={"sysparm_data_source": "ServiceNow"},
                        json={"items": [item]}).json()["result"]["items"]
    assert res["operation"] == "NO_CHANGE" and res["sysId"] == sys_id
    item["values"]["ram"] = "16384"
    [res] = client.post("/api/now/identifyreconcile", params={"sysparm_data_source": "ServiceNow"},
                        json={"items": [item]}).json()["result"]["items"]
    assert res["operation"] == "UPDATE" and res["sysId"] == sys_id
    assert client.get(f"{T}/cmdb_ci_computer/{sys_id}").json()["result"]["ram"] == "16384"


def test_ire_errors(client):
    [res] = client.post("/api/now/identifyreconcile", params={"sysparm_data_source": "ServiceNow"},
                        json={"items": [{"className": "cmdb_ci_computer", "values": {"ram": "1"}}]}).json()["result"]["items"]
    assert res["sysId"] == "Unknown" and [e["error"] for e in res["errors"]] == ["MISSING_MATCHING_ATTRIBUTES", "ABANDONED"]
    r = client.post("/api/now/identifyreconcile", params={"sysparm_data_source": "NoSuchSource"},
                    json={"items": [{"className": "cmdb_ci_computer", "values": {"name": "x"}}]})
    assert r.status_code == 400 and "data source" in r.json()["error"]["message"].lower()
