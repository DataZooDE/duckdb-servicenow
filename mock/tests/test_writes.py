"""Table API writes: POST/PATCH/PUT/DELETE, client sys_id, journals, audit, input display values."""

import re

import pytest

T = "/api/now/table"


def first(client, table, query=""):
    return client.get(f"{T}/{table}", params={"sysparm_query": query, "sysparm_limit": 1,
                                              "sysparm_exclude_reference_link": "true"}).json()["result"][0]


def test_post_creates_record_with_number_and_system_fields(client):
    r = client.post(f"{T}/incident", json={"short_description": "Created by test", "priority": "2"})
    assert r.status_code == 201
    rec = r.json()["result"]
    assert re.fullmatch(r"[0-9a-f]{32}", rec["sys_id"])
    assert re.fullmatch(r"INC\d{7}", rec["number"])
    assert rec["sys_created_by"] == "admin" and rec["sys_mod_count"] == "0"
    assert rec["sys_class_name"] == "incident"
    got = client.get(f"{T}/incident/{rec['sys_id']}").json()["result"]
    assert got["short_description"] == "Created by test" and got["priority"] == "2"


@pytest.mark.assumption("A-16")
def test_post_accepts_client_supplied_sys_id(client):
    sid = "a" * 32
    r = client.post(f"{T}/incident", json={"sys_id": sid, "short_description": "x"})
    assert r.status_code == 201 and r.json()["result"]["sys_id"] == sid


def test_post_ignores_unknown_and_readonly_fields(client):
    r = client.post(f"{T}/incident", json={"short_description": "x", "u_nope": "1", "sys_mod_count": "99"})
    assert r.status_code == 201
    rec = r.json()["result"]
    assert "u_nope" not in rec and rec["sys_mod_count"] == "0"


def test_post_to_parent_table_creates_parent_class(client):
    rec = client.post(f"{T}/task", json={"short_description": "plain task"}).json()["result"]
    assert rec["sys_class_name"] == "task"
    assert rec["number"].startswith("TASK")


def test_patch_updates_and_bumps_mod_count(client):
    rec = first(client, "incident")
    r = client.patch(f"{T}/incident/{rec['sys_id']}", json={"state": "2", "short_description": "patched"})
    assert r.status_code == 200
    out = r.json()["result"]
    assert out["state"] == "2" and out["short_description"] == "patched"
    assert int(out["sys_mod_count"]) == int(rec["sys_mod_count"]) + 1


def test_put_behaves_like_patch(client):
    rec = first(client, "incident")
    r = client.put(f"{T}/incident/{rec['sys_id']}", json={"short_description": "put"})
    assert r.status_code == 200 and r.json()["result"]["short_description"] == "put"
    assert r.json()["result"]["priority"] == rec["priority"]  # untouched fields keep their values


def test_patch_and_delete_missing_record_are_404(client):
    missing = "0" * 32
    assert client.patch(f"{T}/incident/{missing}", json={"state": "2"}).status_code == 404
    assert client.delete(f"{T}/incident/{missing}").status_code == 404


def test_patch_through_wrong_class_is_404(client):
    prb = first(client, "problem")
    assert client.patch(f"{T}/incident/{prb['sys_id']}", json={"state": "2"}).status_code == 404
    assert client.patch(f"{T}/task/{prb['sys_id']}", json={"state": "2"}).status_code == 200


@pytest.mark.assumption("A-20")
def test_delete_is_204_and_writes_audit_row(client):
    rec = first(client, "incident")
    r = client.delete(f"{T}/incident/{rec['sys_id']}")
    assert r.status_code == 204 and r.content == b""
    assert client.get(f"{T}/incident/{rec['sys_id']}").status_code == 404
    audit = client.get(f"{T}/sys_audit_delete", params={"sysparm_query": f"documentkey={rec['sys_id']}"}).json()["result"]
    assert len(audit) == 1 and audit[0]["tablename"] == "incident"


@pytest.mark.assumption("A-19")
def test_work_notes_append_journal_entries(client):
    rec = first(client, "incident")
    client.patch(f"{T}/incident/{rec['sys_id']}", json={"work_notes": "first note"})
    client.patch(f"{T}/incident/{rec['sys_id']}", json={"work_notes": "second note"})
    j = client.get(f"{T}/sys_journal_field", params={
        "sysparm_query": f"element_id={rec['sys_id']}^element=work_notes^ORDERBYsys_created_on"}).json()["result"]
    assert [e["value"] for e in j] == ["first note", "second note"]
    assert j[0]["name"] == "incident"
    # the journal field itself reads empty in raw mode
    assert client.get(f"{T}/incident/{rec['sys_id']}").json()["result"]["work_notes"] == ""


@pytest.mark.assumption("A-1")
def test_input_display_value_resolves_references_and_choices(client):
    user = first(client, "sys_user")
    r = client.post(f"{T}/incident", params={"sysparm_input_display_value": "true"},
                    json={"short_description": "by display", "caller_id": user["name"], "priority": "2 - High"})
    assert r.status_code == 201
    rec = client.get(f"{T}/incident/{r.json()['result']['sys_id']}",
                     params={"sysparm_exclude_reference_link": "true"}).json()["result"]
    assert rec["caller_id"] == user["sys_id"]
    assert rec["priority"] == "2"


def test_invalid_typed_value_is_400_in_strict_mode(client):
    r = client.post(f"{T}/incident", json={"short_description": "x", "priority": "high"})
    assert r.status_code == 400


def test_write_on_unknown_table_is_400(client):
    assert client.post(f"{T}/no_such_table", json={"a": "b"}).status_code == 400


def test_request_log_records_writes(client, base_url):
    import httpx
    httpx.delete(f"{base_url}/__mock/requests")
    client.post(f"{T}/incident", json={"short_description": "logged"})
    log = httpx.get(f"{base_url}/__mock/requests").json()
    assert [(e["method"], e["path"]) for e in log] == [("POST", "/api/now/table/incident")]
    assert '"logged"' in log[0]["body"]


@pytest.mark.assumption("A-8")
def test_duration_is_written_in_the_format_it_is_read(client):
    r = client.post(f"{T}/incident", json={"short_description": "d", "business_duration": "1970-01-02 03:04:05"})
    assert r.status_code == 201
    assert r.json()["result"]["business_duration"] == "1970-01-02 03:04:05"


def test_sys_audit_records_updates_journals_and_deletes_as_an_instance_does(client):
    sid = client.post(f"{T}/incident", json={"short_description": "audited", "active": "true", "state": "1"}).json()["result"]["sys_id"]
    audit = lambda: client.get(f"{T}/sys_audit", params={"sysparm_query": f"documentkey={sid}^ORDERBYsys_created_on",
                                                         "sysparm_fields": "fieldname,oldvalue,newvalue,record_checkpoint,tablename"}).json()["result"]
    assert audit() == []  # inserts are not audited
    client.patch(f"{T}/incident/{sid}", json={"state": "2", "active": "false", "work_notes": "on it"})
    rows = {r["fieldname"]: r for r in audit()}
    assert rows["state"]["oldvalue"] == "1" and rows["state"]["newvalue"] == "2"
    assert rows["active"]["oldvalue"] == "1" and rows["active"]["newvalue"] == "0"
    assert rows["work_notes"]["oldvalue"] == "JOURNAL FIELD ADDITION" and rows["work_notes"]["newvalue"] == "on it"
    assert rows["state"]["record_checkpoint"] == "1" and rows["state"]["tablename"] == "incident"
    client.delete(f"{T}/incident/{sid}")
    assert [r for r in audit() if r["fieldname"] == "DELETED"][0]["record_checkpoint"] == "-1"
