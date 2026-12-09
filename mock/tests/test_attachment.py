"""Attachment API: the bytes of a file, with the rights of the record it belongs to (A-30)."""

import pytest

T = "/api/now/table"
A = "/api/now/attachment"


@pytest.mark.assumption("A-30")
def test_attachment_api_applies_the_records_rights_the_table_api_does_not(client):
    inc = client.get(f"{T}/incident", params={"sysparm_limit": 1, "sysparm_fields": "sys_id"}).json()["result"][0]["sys_id"]
    up = client.post(f"{A}/file", params={"table_name": "incident", "table_sys_id": inc, "file_name": "a.txt"},
                     content=b"\x00\xffbytes", headers={"Content-Type": "application/octet-stream"})
    assert up.status_code == 201
    att = up.json()["result"]["sys_id"]
    assert client.get(f"{A}/{att}/file", headers={"Accept": "*/*"}).content == b"\x00\xffbytes"
    client.post("/__mock/row_acls", json=[{"table": "incident", "hide": f"sys_id={inc}"}])
    try:
        assert client.get(f"{A}/{att}").status_code == 404
        assert client.get(f"{A}/{att}/file").status_code == 404
        listed = client.get(f"{T}/sys_attachment", params={"sysparm_query": f"sys_id={att}"}).json()["result"]
        assert len(listed) == 1
    finally:
        client.post("/__mock/row_acls", json=[])
