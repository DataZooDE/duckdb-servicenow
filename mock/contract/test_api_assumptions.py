"""The REST surface: A-1 … A-4, A-7, A-8, A-12 … A-23."""

from __future__ import annotations

import base64
import json
import re
import secrets
from decimal import Decimal

import httpx
import pytest

INC = "/api/now/table/incident"


# --- A-1 Table API ---------------------------------------------------------------------------------
@pytest.mark.assumption("A-1")
def test_fields_limit_and_total_count(client, records):
    for i in range(3):
        records.create(short_description=f"r{i}")
    params = {"sysparm_query": f"correlation_id={records.tag}", "sysparm_fields": "sys_id,number", "sysparm_limit": 2}
    r = client.get(INC, params=params)
    rows = r.json()["result"]
    assert len(rows) == 2 and all(set(x) == {"sys_id", "number"} for x in rows)
    assert r.headers["X-Total-Count"] == "3"
    quiet = client.get(INC, params=params | {"sysparm_no_count": "true", "sysparm_suppress_pagination_header": "true"})
    assert quiet.headers["X-Total-Count"] == "2" and "Link" not in quiet.headers


@pytest.mark.assumption("A-1")
def test_long_query_needs_suppressed_pagination_header(client, records):
    """A counted page of a long query fails when its Link header (about three times the URL) gets too long; without the
    header the count stays, so paging by the count still works."""
    for i in range(3):
        records.create(short_description=f"long{i}")
    # sys_ids that match nothing make the query long without changing which records match
    q = f"correlation_id={records.tag}^sys_idNOT IN" + ",".join(secrets.token_hex(16) for _ in range(90)) + "^ORDERBYsys_id"
    params = {"sysparm_query": q, "sysparm_fields": "sys_id", "sysparm_limit": 1}
    r = client.get(INC, params=params)
    assert r.status_code == 400 and r.json()["error"]["message"] == "Pagination not supported"
    quiet = client.get(INC, params=params | {"sysparm_suppress_pagination_header": "true"})
    assert quiet.status_code == 200 and quiet.headers["X-Total-Count"] == "3" and "Link" not in quiet.headers


@pytest.mark.assumption("A-1")
def test_display_value_modes_and_reference_links(records, client):
    user = client.get("/api/now/table/sys_user", params={"sysparm_limit": 1, "sysparm_fields": "sys_id,name",
                                                         "sysparm_query": "nameISNOTEMPTY^active=true"}).json()["result"][0]
    sys_id = records.create(short_description="d", caller_id=user["sys_id"], impact="1")

    def get(mode, **extra):
        return records.query(f"sys_id={sys_id}", "caller_id,impact,assigned_to", sysparm_display_value=mode, **extra)[0]
    raw = get("false", sysparm_exclude_reference_link="true")
    assert raw["caller_id"] == user["sys_id"] and raw["impact"] == "1" and raw["assigned_to"] == ""
    both = get("all", sysparm_exclude_reference_link="true")
    assert both["caller_id"]["value"] == user["sys_id"] and both["caller_id"]["display_value"] == user["name"]
    assert both["impact"]["value"] == "1" and both["impact"]["display_value"].startswith("1")
    disp = get("true", sysparm_exclude_reference_link="true")
    assert disp["caller_id"] == user["name"]
    link = get("false")["caller_id"]
    assert link["value"] == user["sys_id"] and link["link"].endswith(f"/sys_user/{user['sys_id']}")


@pytest.mark.assumption("A-1")
def test_unknown_table_and_record_errors(client, observe):
    r = client.get("/api/now/table/no_such_table_xyz", params={"sysparm_limit": 1})
    assert r.status_code >= 400 and "error" in r.json()
    observe("A-1.unknown_table.status", r.status_code)
    r = client.get(f"{INC}/{'0' * 32}")
    assert r.status_code == 404
    observe("A-1.missing_record.message", r.json()["error"]["message"])


@pytest.mark.assumption("A-1")
def test_wrong_password(client, observe):
    with httpx.Client(base_url=client.base_url, auth=("no-such-user", "wrong"), headers={"Accept": "application/json"}) as bad:
        r = bad.get(INC, params={"sysparm_limit": 1})
    assert r.status_code == 401
    observe("A-1.401.message", r.json()["error"]["message"])
    observe("A-1.401.detail", r.json()["error"]["detail"])


@pytest.mark.assumption("A-1")
def test_accepted_url_length(client, observe):
    """The scan keeps query and fields below 8 KB in total; the instance must accept that."""
    def ok(size):
        r = client.get(INC, params={"sysparm_query": "numberIN" + "x" * (size - 60), "sysparm_limit": 1, "sysparm_fields": "sys_id"})
        return r.status_code == 200
    assert ok(8000)
    observe("A-1.url_16k_is_accepted", ok(16000))


# --- A-2 / A-14 Aggregate API ------------------------------------------------------------------------
@pytest.fixture
def stats_rows(records):
    for impact, mod in (("1", "a"), ("1", "b"), ("3", "c")):
        records.create(short_description=mod, impact=impact, urgency="2")
    return records


def stats(client, records, **params):
    r = client.get("/api/now/stats/incident", params={"sysparm_query": f"correlation_id={records.tag}", **params})
    assert r.status_code == 200, f"HTTP {r.status_code}"
    return r.json()["result"]


@pytest.mark.assumption("A-2")
def test_aggregates_and_group_by(client, stats_rows):
    total = stats(client, stats_rows, sysparm_count="true", sysparm_sum_fields="impact", sysparm_min_fields="impact",
                  sysparm_max_fields="impact")["stats"]
    assert total["count"] == "3"
    assert (int(total["sum"]["impact"]), int(total["min"]["impact"]), int(total["max"]["impact"])) == (5, 1, 3)
    groups = stats(client, stats_rows, sysparm_count="true", sysparm_group_by="impact")
    assert {g["groupby_fields"][0]["value"]: g["stats"]["count"] for g in groups} == {"1": "2", "3": "1"}


@pytest.mark.assumption("A-14")
def test_average_precision(client, stats_rows, observe):
    avg = stats(client, stats_rows, sysparm_avg_fields="impact")["stats"]["avg"]["impact"]
    assert abs(Decimal(avg) - Decimal(5) / 3) < Decimal("0.01")
    observe("A-14.avg_decimals", len(avg.partition(".")[2]))


# --- A-3 Batch API -----------------------------------------------------------------------------------
@pytest.mark.assumption("A-3")
def test_batch_is_not_transactional(client, records, observe):
    good = secrets.token_hex(16)
    hdr = [{"name": "Content-Type", "value": "application/json"}, {"name": "Accept", "value": "application/json"}]

    def req(i, method, url, body=None):
        out = {"id": i, "method": method, "url": url, "headers": hdr, "exclude_response_headers": True}
        if body is not None:
            out["body"] = base64.b64encode(json.dumps(body).encode()).decode()
        return out
    r = client.post("/api/now/v1/batch", json={"batch_request_id": "1", "rest_requests": [
        req("1", "POST", INC, {"sys_id": good, "correlation_id": records.tag, "short_description": "batch"}),
        req("2", "PATCH", f"{INC}/{'0' * 32}", {"short_description": "x"}),
        req("3", "PATCH", f"{INC}/{good}", {"short_description": "batch 2"}),
    ]})
    records.ids.append(good)
    assert r.status_code == 200
    served = {s["id"]: s for s in r.json()["serviced_requests"]}
    assert {i: s["status_code"] for i, s in served.items()} == {"1": 201, "2": 404, "3": 200}
    assert json.loads(base64.b64decode(served["1"]["body"]))["result"]["sys_id"] == good
    assert records.query(f"sys_id={good}", "short_description")[0]["short_description"] == "batch 2"
    observe("A-3.unserviced_key_present", "unserviced_requests" in r.json())


# --- A-4 metadata ------------------------------------------------------------------------------------
@pytest.mark.assumption("A-4")
def test_metadata_tables(client):
    def rows(table, query, fields):
        r = client.get(f"/api/now/table/{table}", params={
            "sysparm_query": query, "sysparm_fields": fields, "sysparm_limit": 1000, "sysparm_exclude_reference_link": "true"})
        assert r.status_code == 200, f"{table}: HTTP {r.status_code} (does the user have read access?)"
        return r.json()["result"]
    incident = rows("sys_db_object", "name=incident", "sys_id,name,super_class")[0]
    assert rows("sys_db_object", f"sys_id={incident['super_class']}", "name")[0]["name"] == "task"
    fields = {r["element"]: r for r in rows("sys_dictionary", "nameINincident,task^active=true",
                                            "name,element,internal_type,reference,max_length,read_only,mandatory,display,active,choice")}
    assert fields["caller_id"]["internal_type"] == "reference" and fields["caller_id"]["reference"] == "sys_user"
    assert fields["opened_at"]["internal_type"] == "glide_date_time"
    assert fields["impact"]["internal_type"] == "integer"
    # the dictionary says which fields are dropdowns; short_description only has suggestions, also in sys_choice
    assert fields["impact"]["choice"] in ("1", "3") and fields["category"]["choice"] in ("1", "3")
    assert fields["short_description"]["choice"] == "2" and fields["caller_id"]["choice"] in ("", "0")
    assert any(r["element"] == "short_description" for r in rows("sys_choice", "name=task^inactive=false", "name,element"))
    assert any(r["element"] == "impact" for r in rows("sys_choice", "nameINincident,task^inactive=false", "name,element"))


@pytest.mark.assumption("A-4")
def test_a_table_and_all_its_ancestors_in_one_request(client):
    r = client.get("/api/now/table/sys_db_object", params={
        "sysparm_query": "name=cmdb_ci_server", "sysparm_exclude_reference_link": "true",
        "sysparm_fields": "sys_id,name,super_class,super_class.name,super_class.super_class,super_class.super_class.name"})
    row = r.json()["result"][0]
    assert row["super_class.name"].startswith("cmdb_ci") and row["super_class.super_class.name"].startswith("cmdb")
    assert len(row["super_class"]) == 32 and len(row["super_class.super_class"]) == 32
    assert r.headers["X-Total-Count"] == "1" and "Link" not in r.headers


@pytest.mark.assumption("A-4")
def test_the_ancestor_request_the_extension_sends(client):
    """Hierarchy::Fields(7): id and name per level, and the id of one more parent; all keys come back."""
    fields, path = "name,super_class", "super_class"
    for _ in range(7):
        fields += f",{path}.name,{path}.super_class"
        path += ".super_class"
    r = client.get("/api/now/table/sys_db_object", params={
        "sysparm_query": "nameINcmdb_ci_server,sys_user", "sysparm_exclude_reference_link": "true", "sysparm_fields": fields + ",sys_id"})
    rows = {x["name"]: x for x in r.json()["result"]}
    for row in rows.values():
        assert set(fields.split(",")) <= set(row)
    assert rows["sys_user"]["super_class"] == "" and rows["sys_user"]["super_class.name"] == ""
    walked = [v for k, v in sorted(rows["cmdb_ci_server"].items(), key=lambda kv: len(kv[0])) if k.endswith(".name") and v]
    assert len(walked) >= 2 and walked[-1].startswith("cmdb")


@pytest.mark.assumption("A-4")
def test_key_ranges_are_disjoint_and_complete(client):
    """Parallel streams: [-,a) [a,b) (b... in the order and with the comparison of plain lower-case hex text."""
    def ids(query):
        r = client.get("/api/now/table/sys_user_group", params={
            "sysparm_query": query + "ORDERBYsys_id", "sysparm_fields": "sys_id", "sysparm_limit": "10000", "sysparm_no_count": "true"})
        return [x["sys_id"] for x in r.json()["result"]]
    everything = ids("")
    assert everything == sorted(everything) and len(everything) > 3
    a, b = "5" + "0" * 31, everything[len(everything) * 3 // 4]  # a boundary nobody has, and an existing id
    if a > b:
        a, b = b, a
    parts = [ids(f"sys_id<{a}^"), ids(f"sys_id>={a}^sys_id<{b}^"), ids(f"sys_id>={b}^")]
    assert [x for p in parts for x in p] == everything
    assert b in parts[2]
    first = everything[0]
    assert ids(f"sys_id>{first}^sys_id<{b}^") == [x for x in everything if first < x < b]


# --- A-7 / A-8 wire formats --------------------------------------------------------------------------
@pytest.mark.assumption("A-7")
def test_currency_wire_format(client, observe):
    r = client.get("/api/now/table/sc_req_item", params={"sysparm_query": "priceISNOTEMPTY", "sysparm_fields": "price",
                                                         "sysparm_limit": 5, "sysparm_display_value": "false"})
    values = [x["price"] for x in r.json()["result"] if x.get("price")]
    if not values:
        pytest.skip("no requested item with a price")
    assert all(re.fullmatch(r"([A-Z]{3};)?-?\d+(\.\d+)?", v) for v in values)
    observe("A-7.has_currency_prefix", any(";" in v for v in values))


@pytest.mark.assumption("A-8")
def test_duration_wire_format(records):
    sys_id = records.create(short_description="dur", business_duration="1970-01-02 03:04:05")
    assert records.query(f"sys_id={sys_id}", "business_duration")[0]["business_duration"] == "1970-01-02 03:04:05"


# --- A-15 … A-20 writes ------------------------------------------------------------------------------
@pytest.mark.assumption("A-15")
def test_no_conditional_patch(client, records):
    sys_id = records.create(short_description="old")
    r = client.patch(f"{INC}/{sys_id}", json={"short_description": "new"}, headers={"If-Match": '"never"'})
    assert r.status_code == 200


@pytest.mark.assumption("A-16")
def test_client_supplied_sys_id(client, records, observe):
    wanted = secrets.token_hex(16)
    assert records.create(sys_id=wanted, short_description="mine") == wanted
    r = client.post(INC, json={"sys_id": wanted, "correlation_id": records.tag})
    assert r.status_code >= 400, "a repeated insert with the same sys_id must not create a second record"
    observe("A-16.duplicate_sys_id.status", r.status_code)
    assert len(records.query("")) == 1


@pytest.mark.assumption("A-19")
@pytest.mark.parametrize("field", ["work_notes", "comments"])
def test_journal_fields_append(client, records, field):
    sys_id = records.create(short_description="journal")
    for text in ("first", "second"):
        assert client.patch(f"{INC}/{sys_id}", json={field: text}).status_code == 200
    r = client.get("/api/now/table/sys_journal_field", params={
        "sysparm_query": f"element_id={sys_id}^element={field}", "sysparm_fields": "value"})
    assert {x["value"] for x in r.json()["result"]} == {"first", "second"}


@pytest.mark.assumption("A-20")
def test_deletes_are_audited(client, records, observe):
    sys_id = records.create(short_description="delete me")
    assert client.delete(f"{INC}/{sys_id}").status_code == 204
    records.ids.remove(sys_id)
    r = client.get("/api/now/table/sys_audit_delete", params={
        "sysparm_query": f"documentkey={sys_id}", "sysparm_fields": "tablename,documentkey"})
    observe("env.delete_audit_is_readable", r.status_code == 200 and len(r.json()["result"]) == 1)


# --- A-21 / A-23 -------------------------------------------------------------------------------------
@pytest.mark.assumption("A-21")
@pytest.mark.mock_only
def test_client_credentials_grant(client):
    r = client.post("/oauth_token.do", data={"grant_type": "client_credentials", "client_id": "mock-client",
                                             "client_secret": "mock-secret"})
    assert r.status_code == 200 and r.json()["token_type"] == "Bearer"


@pytest.mark.assumption("A-23")
@pytest.mark.mock_only
def test_rate_limit_response(client):
    client.post("/__mock/faults", json=[{"path": INC, "status": 429, "headers": {"Retry-After": "1"}, "times": 1}])
    r = client.get(INC, params={"sysparm_limit": 1})
    assert r.status_code == 429 and r.headers["Retry-After"] == "1"


NOT_TESTABLE = {
    "A-13": "transaction quotas and semaphores need a large table and quota rules on the instance",
    "A-17": "needs an import-set staging table and a transform map; the route is not implemented yet",
    "A-18": "needs a registered data source and the CMDB roles; the route is not implemented yet",
    "A-22": "needs a JWT provider and a verifier map; the provider is not implemented yet",
}


@pytest.mark.parametrize("assumption", sorted(NOT_TESTABLE))
def test_not_verified(assumption):
    pytest.skip(f"{assumption} NOT VERIFIED: {NOT_TESTABLE[assumption]}")
