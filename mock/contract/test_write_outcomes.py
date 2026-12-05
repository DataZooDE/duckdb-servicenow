"""What the flush of staged writes rests on (docs/design/phase-9-writes.md): a write the instance does not store is still answered
2xx, a DELETE of a missing record is a 404, and a Batch API answer accounts for every sub-request. Only tagged records are touched."""

from __future__ import annotations

import base64
import json
import secrets

import pytest

INC = "/api/now/table/incident"


@pytest.mark.assumption("A-24")
def test_a_write_to_a_read_only_field_is_answered_200_and_ignored(client, records):
    """Why servicenow_last_commit() has verification: the instance does not say that it kept the old value."""
    sys_id = records.create(short_description="read-only probe")
    before = client.get(f"{INC}/{sys_id}", params={"sysparm_fields": "sys_created_by"}).json()["result"]["sys_created_by"]
    r = client.patch(f"{INC}/{sys_id}", json={"sys_created_by": "someone.else", "short_description": "changed"},
                     params={"sysparm_fields": "sys_id,sys_created_by,short_description"})
    assert r.status_code == 200
    echo = r.json()["result"]
    assert echo["short_description"] == "changed"
    assert echo["sys_created_by"] == before  # the echo shows what is stored, not what was sent


@pytest.mark.assumption("A-24")
def test_deleting_a_missing_record_is_a_404(client):
    r = client.delete(f"{INC}/{secrets.token_hex(16)}")
    assert r.status_code == 404


@pytest.mark.assumption("A-3")
def test_a_batch_answer_names_every_sub_request_once(client, records):
    """The flush reconciles each change by its id: every id comes back exactly once, served or unserviced."""
    a, b = records.create(short_description="batch a"), records.create(short_description="batch b")

    def sub(i, sys_id, text):
        return {"id": i, "method": "PATCH", "url": f"{INC}/{sys_id}?sysparm_fields=sys_id,short_description",
                "headers": [{"name": "Content-Type", "value": "application/json"}, {"name": "Accept", "value": "application/json"}],
                "body": base64.b64encode(json.dumps({"short_description": text}).encode()).decode()}

    r = client.post("/api/now/v1/batch", json={"batch_request_id": "w1", "rest_requests": [
        sub("11", a, "batch a2"), sub("12", b, "batch b2"), sub("13", secrets.token_hex(16), "missing")]})
    assert r.status_code == 200
    out = r.json()
    ids = [s["id"] for s in out["serviced_requests"]] + [u if isinstance(u, str) else u["id"] for u in out["unserviced_requests"]]
    assert sorted(ids) == ["11", "12", "13"]
    by_id = {s["id"]: s for s in out["serviced_requests"]}
    assert by_id["11"]["status_code"] == 200 and by_id["13"]["status_code"] == 404
    echo = json.loads(base64.b64decode(by_id["11"]["body"]))["result"]
    assert echo == {"sys_id": a, "short_description": "batch a2"}
