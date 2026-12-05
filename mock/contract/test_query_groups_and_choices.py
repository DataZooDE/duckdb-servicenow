"""What servicenow_query and servicenow_choices rest on: ^NQ joins whole queries with OR, a condition at the end belongs to
the last of them, ORDERBY orders all of them; a table may have a choice list of its own for an inherited field. Read only."""

from __future__ import annotations

import pytest

INC = "/api/now/table/incident"
A, B = "active=true^priority=1", "category=network"


def ids(client, query, limit=1000):
    r = client.get(INC, params={"sysparm_query": query, "sysparm_fields": "sys_id", "sysparm_limit": limit})
    assert r.status_code == 200, f"HTTP {r.status_code} {r.text[:200]}"
    return [row["sys_id"] for row in r.json()["result"]]


@pytest.mark.assumption("A-11")
def test_nq_is_or_of_whole_queries(client):
    a, b = set(ids(client, A)), set(ids(client, B))
    assert a and b and a != b
    assert set(ids(client, f"{A}^NQ{B}")) == a | b


@pytest.mark.assumption("A-11")
def test_a_condition_at_the_end_belongs_to_the_last_group(client, observe):
    """Why servicenow_query puts the key of the next page into every group."""
    both = sorted(ids(client, f"{A}^NQ{B}^ORDERBYsys_id"))
    middle = both[len(both) // 2]
    at_end = set(ids(client, f"{A}^NQ{B}^sys_id>{middle}"))
    in_each = set(ids(client, f"{A}^sys_id>{middle}^NQ{B}^sys_id>{middle}"))
    assert in_each == {i for i in both if i > middle}
    assert at_end == set(ids(client, A)) | {i for i in ids(client, B) if i > middle}
    observe("A-11.nq_condition_at_end_returns_wrong_records", bool(at_end - in_each))


@pytest.mark.assumption("A-11")
def test_orderby_orders_all_groups(client):
    for query in (f"{A}^NQ{B}^ORDERBYsys_id", f"{A}^ORDERBYsys_id^NQ{B}"):
        got = ids(client, query)
        assert got == sorted(got), query


@pytest.mark.assumption("A-4")
def test_a_table_may_have_its_own_list_for_an_inherited_field(client):
    def values(table, element):
        r = client.get("/api/now/table/sys_choice", params={"sysparm_query": f"name={table}^element={element}", "sysparm_fields": "value"})
        assert r.status_code == 200
        return {row["value"] for row in r.json()["result"]}

    assert values("incident", "state")  # incident's own list for task's state
    assert values("incident", "priority") == set()  # none: the form shows task's
    assert values("task", "priority") >= {"1", "2", "3", "4", "5"}


def count(client, query):
    r = client.get(INC, params={"sysparm_query": query, "sysparm_fields": "sys_id", "sysparm_limit": 1})
    assert r.status_code == 200, f"HTTP {r.status_code} {r.text[:200]}"
    return int(r.headers["x-total-count"])


@pytest.mark.assumption("A-11")
def test_what_changes_nothing_in_an_encoded_query(client):
    """Why servicenow_query drops empty terms, EQ and a leading NQ before it adds conditions."""
    both = count(client, "active=true^priority=1")
    assert count(client, "active=true^") == count(client, "^active=true") == count(client, "active=true")
    assert count(client, "active=true^EQ^priority=1") == count(client, "active=true^EQ ^priority=1") == both
    assert count(client, "NQactive=true") == count(client, "active=true")


@pytest.mark.assumption("A-11")
def test_a_bare_nq_is_ignored(client):
    """Why servicenow_query refuses one: the conditions after it are ANDed, not ORed."""
    assert count(client, "active=true^NQ^priority=1") == count(client, "active=true^priority=1")
    assert count(client, "active=true^NQ") == count(client, "active=true")


@pytest.mark.assumption("A-11")
def test_a_condition_after_a_trailing_caret_becomes_part_of_the_value(client):
    """'^^' is a '^' in a value: why a trailing '^' must go before the scan appends its conditions."""
    assert count(client, "active=true^^priority=1") != count(client, "active=true^priority=1")
    assert count(client, "active=true^^priority=1") == count(client, "active=true^^")
