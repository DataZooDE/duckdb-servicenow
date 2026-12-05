"""A-2, A-14: what the Aggregate API does where several answers were possible, and what Top-N, dropdown and .display
pushdown rest on (docs/design/phase-7-aggregates-topn.md)."""

from __future__ import annotations

import pytest

INC = "/api/now/table/incident"
STATS = "/api/now/stats/incident"


def stats(client, records, query="", **params):
    r = client.get(STATS, params={"sysparm_query": f"correlation_id={records.tag}" + (f"^{query}" if query else ""), **params})
    assert r.status_code == 200, f"HTTP {r.status_code} {r.text[:200]}"
    return r.json()["result"]


def groups(result):
    return {tuple(sorted((f["field"], f["value"]) for f in g["groupby_fields"])): int(g["stats"]["count"]) for g in result}


@pytest.mark.assumption("A-2")
def test_group_fields_are_named_not_ordered(client, records, observe):
    records.create(short_description="a", impact="1", active="true")
    g = stats(client, records, sysparm_count="true", sysparm_group_by="impact,active")[0]["groupby_fields"]
    assert {f["field"] for f in g} == {"impact", "active"}
    observe("A-2.group_by_impact_active_comes_as", [f["field"] for f in g])


@pytest.mark.assumption("A-2")
def test_display_of_groups(client, records):
    records.create(short_description="a", impact="1")
    g = stats(client, records, sysparm_count="true", sysparm_group_by="impact", sysparm_display_value="all")
    assert g[0]["groupby_fields"][0] == {"field": "impact", "value": "1", "display_value": "1 - High"}


@pytest.mark.assumption("A-2")
def test_text_groups_are_merged_by_case(client, records, observe):
    """Why the optimizer rule does not group by text."""
    for text in ("printer", "PRINTER", "Printer"):
        records.create(short_description=text)
    g = stats(client, records, sysparm_count="true", sysparm_group_by="short_description")
    observe("A-2.case_is_merged", len(g) == 1)
    assert sum(groups(g).values()) == 3


@pytest.mark.assumption("A-2")
def test_empty_values_are_one_group(client, records):
    records.create(short_description="a", close_code="")
    records.create(short_description="b")
    assert groups(stats(client, records, sysparm_count="true", sysparm_group_by="close_code")) == {(("close_code", ""),): 2}


@pytest.mark.assumption("A-2")
def test_no_rows(client, records):
    one = stats(client, records, "impact=2^impact=3", sysparm_count="true", sysparm_sum_fields="impact", sysparm_min_fields="opened_at",
                sysparm_avg_fields="impact")["stats"]
    assert (one["count"], one["sum"]["impact"], one["min"]["opened_at"], one["avg"]["impact"]) == ("0", "", "", "")
    assert stats(client, records, "impact=2^impact=3", sysparm_count="true", sysparm_group_by="impact") == []


@pytest.mark.assumption("A-2")
def test_limit_is_ignored(client, records):
    for i in range(4):
        records.create(short_description=f"limit {i}")
    assert len(stats(client, records, sysparm_count="true", sysparm_group_by="short_description", sysparm_limit="2")) == 4


@pytest.mark.assumption("A-2")
def test_a_condition_on_an_unknown_field_is_ignored(client, records):
    """Why the extension checks the field names of a raw query itself."""
    records.create(short_description="a")
    r = client.get(STATS, params={"sysparm_query": f"correlation_id={records.tag}^nope=1", "sysparm_count": "true"},
                   headers={"X-Mock-Strict": "false"})
    assert r.json()["result"]["stats"]["count"] == "1"


@pytest.mark.assumption("A-2")
@pytest.mark.parametrize("params,status,message", [
    ({"sysparm_count": "true", "sysparm_group_by": "nope"}, 403, "Insufficient rights to aggregate records"),
    ({"sysparm_sum_fields": "nope"}, 403, "Insufficient rights to aggregate records"),
    ({"sysparm_group_by": "impact"}, 400, "No request parameter for aggregate operation specified"),
    ({"sysparm_count": "true", "sysparm_group_by": "impact", "sysparm_having": "nonsense"}, 400,
     "Invalid HAVING clause: wrong number of arguments"),
])
def test_errors(client, params, status, message):
    r = client.get(STATS, params=params)
    assert (r.status_code, r.json()["error"]["message"]) == (status, message)


@pytest.mark.assumption("A-2")
def test_having(client, records):
    for impact in ("1", "1", "3"):
        records.create(short_description="h", impact=impact)
    for having in ("count^*^>^1", "count^impact^>^1"):
        assert groups(stats(client, records, sysparm_count="true", sysparm_group_by="impact", sysparm_having=having)) == {
            (("impact", "1"),): 2}


@pytest.mark.assumption("A-14")
def test_min_and_max_of_a_reference_compare_names(client, records, observe):
    users = client.get("/api/now/table/sys_user", params={
        "sysparm_query": "nameISNOTEMPTY^active=true^ORDERBYname", "sysparm_fields": "sys_id,name", "sysparm_limit": 2}).json()["result"]
    for u in users:
        records.create(short_description="r", caller_id=u["sys_id"])
    low = stats(client, records, sysparm_min_fields="caller_id")["stats"]["min"]["caller_id"]
    observe("A-14.min_of_a_reference_is_the_name", low == users[0]["name"])


@pytest.mark.assumption("A-14")
def test_duration_format(client, records):
    for wire in ("1970-01-03 04:05:06", "1970-01-01 00:00:10"):
        records.create(short_description="d", business_duration=wire)
    s = stats(client, records, sysparm_sum_fields="business_duration", sysparm_min_fields="business_duration")["stats"]
    assert (s["sum"]["business_duration"], s["min"]["business_duration"]) == ("2 04:05:16", "00:00:10")


# --- ORDER BY ... LIMIT ------------------------------------------------------------------------------
@pytest.mark.assumption("A-12")
def test_order_of_empty_values(records, observe):
    records.create(short_description="no")
    for wire in ("2026-07-01 12:00:00", "2026-07-02 12:00:00"):
        records.create(short_description="yes", work_start=wire)

    def order(o):
        return [r["work_start"] for r in records.query(o + "work_start", "work_start")]
    assert [v for v in order("ORDERBY") if v] == ["2026-07-01 12:00:00", "2026-07-02 12:00:00"]
    assert [v for v in order("ORDERBYDESC") if v] == ["2026-07-02 12:00:00", "2026-07-01 12:00:00"]
    observe("A-12.empty_is_first_ascending", order("ORDERBY")[0] == "")
    observe("A-12.empty_is_last_descending", order("ORDERBYDESC")[-1] == "")


# --- dropdowns stored as integers: comparisons are claimed as EXACT -----------------------------------------
@pytest.mark.assumption("A-9")
def test_integer_dropdowns_compare_as_numbers(records):
    ids = {v: records.create(short_description="c", impact=v) for v in ("1", "2", "3")}
    for v, sys_id in ids.items():
        assert records.match(f"impact={v}") == {sys_id}
    assert records.match("impactIN1,3") == {ids["1"], ids["3"]}


# --- .display filters: the dot-walked display field must find every record DuckDB would keep ------------------
@pytest.mark.assumption("A-5")
def test_a_reference_is_found_by_the_name_it_shows(client, records):
    user = client.get("/api/now/table/sys_user", params={
        "sysparm_query": "nameLIKE ^active=true^ORDERBYname", "sysparm_fields": "sys_id", "sysparm_limit": 1}).json()["result"][0]["sys_id"]
    mine = records.create(short_description="r", caller_id=user)
    records.create(short_description="r")
    shown = records.query(f"sys_id={mine}", "caller_id", sysparm_display_value="all")[0]["caller_id"]["display_value"]
    assert records.match(f"caller_id.name={shown}") == {mine}
    assert records.match(f"caller_id.nameIN{shown},nobody") == {mine}
    assert records.match(f"caller_id.nameSTARTSWITH{shown[:4]}") == {mine}


@pytest.mark.assumption("A-5")
def test_a_dropdown_is_found_by_the_label_it_shows(client, records):
    mine = records.create(short_description="l", impact="2")
    shown = records.query(f"sys_id={mine}", "impact", sysparm_display_value="all")[0]["impact"]["display_value"]
    rows = client.get("/api/now/table/sys_choice", params={
        "sysparm_query": f"label={shown}", "sysparm_fields": "value", "sysparm_limit": 1000}).json()["result"]
    assert "2" in {r["value"] for r in rows}


@pytest.mark.assumption("A-2")
def test_group_by_a_field_of_the_referenced_record(client, records):
    user = client.get("/api/now/table/sys_user", params={
        "sysparm_query": "active=true^ORDERBYname", "sysparm_fields": "sys_id,user_name", "sysparm_limit": 1}).json()["result"][0]
    records.create(short_description="w", caller_id=user["sys_id"])
    g = stats(client, records, sysparm_count="true", sysparm_group_by="caller_id.user_name", sysparm_display_value="all")
    assert (g[0]["groupby_fields"][0]["field"], g[0]["groupby_fields"][0]["value"]) == ("caller_id.user_name", user["user_name"])


# --- hand-written queries (servicenow_aggregate, later servicenow_query): what the extension accepts must do what it says ------
@pytest.mark.assumption("A-5")
def test_spaces_and_line_breaks_do_not_matter(records):
    one, other = records.create(short_description="s", impact="1"), records.create(short_description="s", impact="2")
    for q in (" impact=1", "impact = 1", "impact =1", "impact IN 1,7", "\n\timpact=1", "impact=1^GROUPBYstate", "impact=1^ORDERBY number"):
        assert records.match(q) == {one}, repr(q)
    assert records.match("impact=1^OR impact=2") == {one, other}


@pytest.mark.assumption("A-5")
@pytest.mark.parametrize("condition", ["impactEQUALS1", "impactNOTIN1", "impactin1", "ImpactIN1", "Impact=1", "impact", "impactTypo=1"])
def test_a_condition_that_is_not_understood_is_ignored(client, records, condition):
    """Why the extension refuses these."""
    records.create(short_description="u", impact="3")
    r = client.get(STATS, params={"sysparm_query": f"correlation_id={records.tag}^{condition}", "sysparm_count": "true"},
                   headers={"X-Mock-Strict": "false"})
    assert r.json()["result"]["stats"]["count"] == "1"


@pytest.mark.assumption("A-11")
def test_a_doubled_caret_is_a_caret(records):
    mine = records.create(short_description="a^impact=1")
    records.create(short_description="a")
    assert records.match("short_description=a^^impact=1") == {mine}
    assert records.match("short_descriptionLIKE^^impact") == {mine}


@pytest.mark.assumption("A-9")
def test_an_empty_integer_is_not_zero(client):
    """On the instance's own data: an integer dropdown cannot be emptied through the API. EXACT pushdown rests on this."""
    def total(q):
        r = client.get(INC, params={"sysparm_query": q, "sysparm_fields": "sys_id", "sysparm_limit": 1})
        return int(r.headers["X-Total-Count"])
    if total("business_stcISEMPTY") == 0:
        pytest.skip("INCONCLUSIVE: every incident has a value")
    assert total("business_stc=0") + total("business_stc!=0^business_stcISNOTEMPTY") + total("business_stcISEMPTY") == total("")
    assert total("business_stcISEMPTY^business_stcIN0,1") == 0 == total("business_stcISEMPTY^business_stc<=0")
