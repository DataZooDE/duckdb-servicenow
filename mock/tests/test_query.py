"""Encoded query semantics: typed operators, grouping, ordering, dot-walking, strict mode."""

import pytest

T = "/api/now/table"


def q(client, table, query, fields="sys_id", **extra):
    params = {"sysparm_query": query, "sysparm_fields": fields, "sysparm_limit": 10000,
              "sysparm_exclude_reference_link": "true", **extra}
    r = client.get(f"{T}/{table}", params=params)
    assert r.status_code == 200, r.text
    return r.json()["result"]


def ids(rows):
    return {r["sys_id"] for r in rows}


def all_incidents(client):
    return q(client, "incident", "", fields="sys_id,priority,state,active,opened_at,short_description,"
             "caller_id,assigned_to,category,sys_mod_count,number")


@pytest.mark.assumption("A-5")
def test_integer_comparison_is_numeric_not_lexical(client):
    rows = all_incidents(client)
    expected = {r["sys_id"] for r in rows if int(r["priority"]) < 10 and int(r["priority"]) >= 3}
    assert ids(q(client, "incident", "priority>=3^priority<10")) == expected


def test_or_binds_to_previous_term(client):
    rows = all_incidents(client)
    expected = {r["sys_id"] for r in rows if r["priority"] in ("1", "2") and r["active"] == "true"}
    assert ids(q(client, "incident", "priority=1^ORpriority=2^active=true")) == expected


def test_nq_groups_are_ored(client):
    rows = all_incidents(client)
    expected = {r["sys_id"] for r in rows
                if (r["priority"] == "1" and r["active"] == "true") or r["state"] == "3"}
    assert ids(q(client, "incident", "priority=1^active=true^NQstate=3")) == expected


def test_in_and_not_in(client):
    rows = all_incidents(client)
    assert ids(q(client, "incident", "stateIN1,2")) == {r["sys_id"] for r in rows if r["state"] in ("1", "2")}
    assert ids(q(client, "incident", "stateNOT IN1,2")) == {r["sys_id"] for r in rows if r["state"] not in ("1", "2")}


@pytest.mark.assumption("A-9")
def test_string_equality_and_like_are_case_insensitive(client):
    rows = all_incidents(client)
    target = rows[0]["short_description"]
    expected = {r["sys_id"] for r in rows if r["short_description"].lower() == target.lower()}
    assert ids(q(client, "incident", f"short_description={target.upper()}")) == expected
    word = target.split()[0].lower()
    expected = {r["sys_id"] for r in rows if word in r["short_description"].lower()}
    assert ids(q(client, "incident", f"short_descriptionLIKE{word.upper()}")) == expected
    expected_not = {r["sys_id"] for r in rows} - expected
    assert ids(q(client, "incident", f"short_descriptionNOT LIKE{word}")) == expected_not


def test_startswith_endswith(client):
    rows = all_incidents(client)
    assert ids(q(client, "incident", "numberSTARTSWITHINC00100")) == {
        r["sys_id"] for r in rows if r["number"].startswith("INC00100")}
    assert ids(q(client, "incident", "numberENDSWITH1")) == {r["sys_id"] for r in rows if r["number"].endswith("1")}


@pytest.mark.assumption("A-10")
def test_isempty_isnotempty_on_reference(client):
    rows = all_incidents(client)
    empty = {r["sys_id"] for r in rows if r["assigned_to"] == ""}
    assert empty, "seed should have unassigned incidents"
    assert ids(q(client, "incident", "assigned_toISEMPTY")) == empty
    assert ids(q(client, "incident", "assigned_toISNOTEMPTY")) == {r["sys_id"] for r in rows} - empty


@pytest.mark.assumption("A-5")
def test_between_on_datetime_including_dategenerate(client):
    rows = all_incidents(client)
    lo, hi = "2026-01-03 00:00:00", "2026-01-06 23:59:59"
    expected = {r["sys_id"] for r in rows if lo <= r["opened_at"] <= hi}
    assert expected
    assert ids(q(client, "incident", f"opened_atBETWEEN{lo}@{hi}")) == expected
    js = ("opened_atBETWEENjavascript:gs.dateGenerate('2026-01-03','00:00:00')"
          "@javascript:gs.dateGenerate('2026-01-06','23:59:59')")
    assert ids(q(client, "incident", js)) == expected


@pytest.mark.assumption("A-12")
def test_keyset_pagination_on_sys_id(client):
    every = ids(q(client, "incident", ""))
    seen, last = [], ""
    while True:
        cond = f"sys_id>{last}^ORDERBYsys_id" if last else "ORDERBYsys_id"
        page = q(client, "incident", cond, sysparm_limit=7, sysparm_no_count="true")
        if not page:
            break
        assert [r["sys_id"] for r in page] == sorted(r["sys_id"] for r in page)
        seen += [r["sys_id"] for r in page]
        last = page[-1]["sys_id"]
    assert len(seen) == len(every) and set(seen) == every


def test_orderbydesc(client):
    rows = q(client, "incident", "ORDERBYDESCnumber", fields="number")
    assert [r["number"] for r in rows] == sorted((r["number"] for r in rows), reverse=True)


def test_dot_walk(client):
    users = q(client, "sys_user", "", fields="sys_id,name")
    name = users[0]["name"]
    rows = all_incidents(client)
    expected = {r["sys_id"] for r in rows if r["caller_id"] == users[0]["sys_id"]}
    assert ids(q(client, "incident", f"caller_id.name={name}")) == expected


def test_task_query_with_subclass_filter(client):
    rows = q(client, "task", "sys_class_name=problem", fields="sys_id,sys_class_name")
    assert rows and {r["sys_class_name"] for r in rows} == {"problem"}


def test_strict_mode_rejects_unknown_field_and_operator(client):
    r = client.get(f"{T}/incident", params={"sysparm_query": "no_such_field=1"})
    assert r.status_code == 400
    r = client.get(f"{T}/incident", params={"sysparm_query": "priority~~1"})
    assert r.status_code == 400


@pytest.mark.assumption("A-5")
def test_non_strict_mode_ignores_invalid_condition_like_an_instance(client):
    r = client.get(f"{T}/incident", params={"sysparm_query": "no_such_field=1", "sysparm_limit": 10000},
                   headers={"X-Mock-Strict": "false"})
    assert r.status_code == 200
    assert len(r.json()["result"]) == int(client.get(f"{T}/incident", params={"sysparm_limit": 1}).headers["X-Total-Count"])


def test_limit_is_capped(client, base_url):
    r = client.get(f"{T}/sys_dictionary", params={"sysparm_limit": 999999, "sysparm_fields": "sys_id"})
    assert r.status_code == 200
    assert len(r.json()["result"]) <= 10000
