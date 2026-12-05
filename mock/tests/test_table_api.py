"""Table API core: auth, envelopes, wire formats, inheritance, metadata tables."""

import re

import pytest

T = "/api/now/table"


# ------------------------------------------------------------------ auth ----

def test_unauthenticated_request_is_401_with_envelope(anon):
    r = anon.get(f"{T}/incident")
    assert r.status_code == 401
    body = r.json()
    assert body["status"] == "failure"
    assert "message" in body["error"]


def test_wrong_password_is_401(base_url):
    import httpx
    r = httpx.get(f"{base_url}{T}/incident", auth=("admin", "nope"))
    assert r.status_code == 401


def test_unknown_table_is_400_invalid_table(client):
    r = client.get(f"{T}/no_such_table")
    assert r.status_code == 400
    assert r.json()["error"]["message"] == "Invalid table no_such_table"


# --------------------------------------------------------------- reading ----

@pytest.mark.assumption("A-1")
def test_list_returns_result_array_and_total_count(client):
    r = client.get(f"{T}/incident", params={"sysparm_limit": 5})
    assert r.status_code == 200
    assert len(r.json()["result"]) == 5
    assert int(r.headers["X-Total-Count"]) > 5


@pytest.mark.assumption("A-1")
def test_no_count_reports_only_this_page(client):
    r = client.get(f"{T}/incident", params={"sysparm_limit": 1, "sysparm_no_count": "true"})
    assert r.headers["X-Total-Count"] == "1" and "Link" not in r.headers


@pytest.mark.assumption("A-1")
def test_link_header_has_next_page(client):
    r = client.get(f"{T}/incident", params={"sysparm_limit": 2})
    assert 'rel="next"' in r.headers["Link"]
    r = client.get(f"{T}/incident", params={"sysparm_limit": 2, "sysparm_suppress_pagination_header": "true"})
    assert "Link" not in r.headers


@pytest.mark.assumption("A-6")
def test_raw_wire_formats(client):
    rec = client.get(f"{T}/incident", params={"sysparm_limit": 1}).json()["result"][0]
    assert re.fullmatch(r"[0-9a-f]{32}", rec["sys_id"])
    # every value is a string; date-times are UTC 'YYYY-MM-DD HH:MM:SS'
    assert re.fullmatch(r"\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}", rec["opened_at"])
    assert rec["active"] in ("true", "false")
    assert re.fullmatch(r"\d+", rec["sys_mod_count"])
    # reference with link by default
    assert set(rec["caller_id"]) == {"link", "value"}
    assert rec["caller_id"]["link"].endswith("/api/now/table/sys_user/" + rec["caller_id"]["value"])
    # choice raw value
    assert rec["priority"] in {"1", "2", "3", "4", "5"}


def test_exclude_reference_link(client):
    rec = client.get(f"{T}/incident", params={"sysparm_limit": 1, "sysparm_exclude_reference_link": "true"}).json()["result"][0]
    assert isinstance(rec["caller_id"], str)


def test_display_value_true_and_all(client):
    rec = client.get(f"{T}/incident", params={"sysparm_limit": 1, "sysparm_display_value": "true"}).json()["result"][0]
    assert rec["priority"].split(" - ")[0] in {"1", "2", "3", "4", "5"}
    assert isinstance(rec["caller_id"], dict) and "display_value" in rec["caller_id"]
    rec = client.get(f"{T}/incident", params={"sysparm_limit": 1, "sysparm_display_value": "all"}).json()["result"][0]
    assert set(rec["priority"]) == {"display_value", "value"}
    assert set(rec["caller_id"]) == {"display_value", "value", "link"}
    assert set(rec["short_description"]) == {"display_value", "value"}


def test_fields_projection(client):
    rec = client.get(f"{T}/incident", params={"sysparm_limit": 1, "sysparm_fields": "number,short_description"}).json()["result"][0]
    assert set(rec) == {"number", "short_description"}


def test_get_single_record_and_404(client):
    rec = client.get(f"{T}/incident", params={"sysparm_limit": 1}).json()["result"][0]
    r = client.get(f"{T}/incident/{rec['sys_id']}")
    assert r.json()["result"]["number"] == rec["number"]
    r = client.get(f"{T}/incident/{'0' * 32}")
    assert r.status_code == 404
    assert r.json()["error"]["message"] == "No Record found"


# ----------------------------------------------------------- inheritance ----

def test_task_returns_all_subclasses(client):
    classes = {r["sys_class_name"] for r in client.get(f"{T}/task", params={"sysparm_fields": "sys_class_name", "sysparm_limit": 10000}).json()["result"]}
    assert {"incident", "problem", "change_request", "sc_req_item"} <= classes


def test_incident_only_returns_incidents_and_has_inherited_fields(client):
    rows = client.get(f"{T}/incident", params={"sysparm_limit": 10000}).json()["result"]
    assert {r["sys_class_name"] for r in rows} == {"incident"}
    assert "assignment_group" in rows[0]  # defined on task
    assert "caller_id" in rows[0]  # defined on incident


def test_task_does_not_expose_subclass_fields(client):
    rec = client.get(f"{T}/task", params={"sysparm_limit": 1}).json()["result"][0]
    assert "caller_id" not in rec


# -------------------------------------------------------------- metadata ----

@pytest.mark.assumption("A-4")
def test_sys_db_object_has_super_class(client):
    rows = client.get(f"{T}/sys_db_object", params={"sysparm_query": "name=incident", "sysparm_exclude_reference_link": "true"}).json()["result"]
    assert len(rows) == 1
    task = client.get(f"{T}/sys_db_object/{rows[0]['super_class']}").json()["result"]
    assert task["name"] == "task"


@pytest.mark.assumption("A-4")
def test_sys_dictionary_describes_fields(client):
    rows = client.get(f"{T}/sys_dictionary", params={"sysparm_query": "name=incident^element=caller_id", "sysparm_exclude_reference_link": "true"}).json()["result"]
    assert len(rows) == 1
    assert rows[0]["internal_type"] == "reference"
    assert rows[0]["reference"] == "sys_user"
    # the collection row (element empty) exists for each table
    coll = client.get(f"{T}/sys_dictionary", params={"sysparm_query": "name=incident^elementISEMPTY"}).json()["result"]
    assert len(coll) == 1


@pytest.mark.assumption("A-4")
def test_sys_choice_lists_values(client):
    rows = client.get(f"{T}/sys_choice", params={"sysparm_query": "name=task^element=priority^inactive=false"}).json()["result"]
    assert {r["value"] for r in rows} >= {"1", "2", "3", "4", "5"}


def test_display_field_marked_in_dictionary(client):
    rows = client.get(f"{T}/sys_dictionary", params={"sysparm_query": "name=sys_user^display=true"}).json()["result"]
    assert [r["element"] for r in rows] == ["name"]


def test_row_acls_shorten_pages_but_not_the_raw_count(client):
    """The limit counts hidden rows, so a page can be empty while more readable records follow."""
    client.post("/__mock/row_acls", json=[{"table": "incident", "hide": "active=true"}])
    params = {"sysparm_query": "ORDERBYDESCactive", "sysparm_fields": "sys_id,active", "sysparm_limit": 5,
              "sysparm_no_count": "true"}
    r = client.get("/api/now/table/incident", params=params)
    assert r.json()["result"] == [] and r.headers["X-Total-Count"] == "5" and "Link" not in r.headers


def test_a_field_can_be_added_at_runtime_and_reset_removes_it(client, base_url):
    client.post("/__mock/field", json={"table": "incident", "name": "u_new", "internal_type": "integer"})
    q = {"sysparm_query": "name=incident^element=u_new", "sysparm_fields": "element"}
    assert len(client.get("/api/now/table/sys_dictionary", params=q).json()["result"]) == 1
    client.post("/__mock/reset")
    assert client.get("/api/now/table/sys_dictionary", params=q).json()["result"] == []


def test_over_long_urls_are_refused(client):
    r = client.get("/api/now/table/incident", params={"sysparm_query": "numberIN" + ",".join(["x" * 32] * 300)})
    assert r.status_code == 414


def test_dot_walked_fields(client):
    params = {"sysparm_query": "name=cmdb_ci_server", "sysparm_exclude_reference_link": "true",
              "sysparm_fields": "name,super_class,super_class.name,super_class.super_class.name,super_class.super_class.super_class"}
    row = client.get("/api/now/table/sys_db_object", params=params).json()["result"][0]
    assert row["super_class.name"] == "cmdb_ci_computer" and row["super_class.super_class.name"] == "cmdb_ci"
    assert row["super_class.super_class.super_class"] == ""
    client.post("/__mock/row_acls", json=[{"table": "sys_db_object", "hide": "name=cmdb_ci_computer"}])
    row = client.get("/api/now/table/sys_db_object", params=params).json()["result"][0]
    assert row["super_class"] and row["super_class.name"] == "" and row["super_class.super_class.name"] == ""


def test_a_field_can_be_removed_again(client, base_url):
    import httpx
    httpx.post(f"{base_url}/__mock/field", json={"table": "task", "name": "u_gone", "internal_type": "string"}).raise_for_status()
    assert "u_gone" in client.get("/api/now/table/problem", params={"sysparm_limit": 1}).json()["result"][0]
    r = httpx.post(f"{base_url}/__mock/field/remove", json={"table": "task", "name": "u_gone"})
    assert r.status_code == 200, r.text[:300]
    assert "u_gone" not in client.get("/api/now/table/problem", params={"sysparm_limit": 1}).json()["result"][0]
    d = client.get("/api/now/table/sys_dictionary", params={"sysparm_query": "name=task^element=u_gone"}).json()["result"]
    assert d == []
