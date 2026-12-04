"""A-5, A-6, A-9, A-10, A-11 and != on empty values: the pushdown classification rests on these.

EXACT means the instance returns exactly the rows DuckDB would keep; SUPERSET means at least those.
"""

from __future__ import annotations

import datetime as dt

import pytest


# --- A-6: date-times are UTC on the wire, in both directions ---------------------------------------
@pytest.mark.assumption("A-6")
def test_created_on_is_utc(records):
    sys_id = records.create(short_description="utc")
    raw = records.query(f"sys_id={sys_id}", "sys_created_on")[0]["sys_created_on"]
    created = dt.datetime.strptime(raw, "%Y-%m-%d %H:%M:%S").replace(tzinfo=dt.UTC)
    assert abs((dt.datetime.now(dt.UTC) - created).total_seconds()) < 300


@pytest.mark.assumption("A-6")
@pytest.mark.parametrize("wire", ["2026-03-29 00:30:00", "2026-03-29 01:30:00", "2026-10-25 00:30:00", "2026-07-01 23:59:59"])
def test_date_time_round_trip(records, wire):
    sys_id = records.create(short_description="dt", opened_at=wire)
    assert records.query(f"sys_id={sys_id}", "opened_at")[0]["opened_at"] == wire


@pytest.mark.assumption("A-6")
def test_date_time_literals_in_queries_are_utc(records, client, observe):
    """Pushed as EXACT: a literal must mean the same instant as the stored wire value."""
    sys_id = records.create(short_description="dt", opened_at="2026-07-01 12:00:00")
    cell = records.query(f"sys_id={sys_id}", "opened_at", sysparm_display_value="all")[0]["opened_at"]
    # a user in UTC cannot tell UTC literals from user-time literals
    observe("env.test_user_is_not_utc", "12:00:00" not in cell["display_value"])
    assert records.match("opened_at=2026-07-01 12:00:00") == {sys_id}
    assert records.match("opened_at>=2026-07-01 12:00:00") == {sys_id}
    assert records.match("opened_at<=2026-07-01 12:00:00") == {sys_id}
    assert records.match("opened_at>2026-07-01 12:00:00") == set()
    assert records.match("opened_at<2026-07-01 12:00:00") == set()
    assert records.match("opened_at>2026-07-01 11:59:59") == {sys_id}


# --- A-9: string comparison ----------------------------------------------------------------------
@pytest.mark.assumption("A-9")
@pytest.mark.parametrize("op,literal,exact", [
    ("=", "Printer offline", "Printer offline"),
    ("IN", "Printer offline,other", "Printer offline"),
    ("STARTSWITH", "Printer", "Printer offline"),
    ("ENDSWITH", "offline", "Printer offline"),
    ("LIKE", "inter off", "Printer offline"),
])
def test_string_operators_return_a_superset(records, observe, op, literal, exact):
    same = records.create(short_description=exact)
    upper = records.create(short_description=exact.upper())
    other = records.create(short_description="Something else")
    got = records.match(f"short_description{op}{literal}")
    assert same in got, "the exact match must never be missing"
    assert other not in got
    observe(f"A-9.{op}.case_insensitive", upper in got)


@pytest.mark.assumption("A-9")
def test_umlauts_and_trailing_spaces(records, observe):
    umlaut = records.create(short_description="Müller Kühlung")
    plain = records.create(short_description="Muller Kuhlung")
    got = records.match("short_description=Müller Kühlung")
    assert umlaut in got
    observe("A-9.accent_insensitive", plain in got)
    upper = records.match("short_description=MÜLLER KÜHLUNG")
    observe("A-9.umlaut_case_insensitive", umlaut in upper)


# --- A-10: empty values ----------------------------------------------------------------------------
@pytest.mark.assumption("A-10")
def test_isempty_covers_missing_and_empty_strings(records, observe):
    missing = records.create(description="x")
    empty = records.create(description="x", short_description="")
    filled = records.create(description="x", short_description="filled")
    assert records.match("short_descriptionISEMPTY") == {missing, empty}
    assert records.match("short_descriptionISNOTEMPTY") == {filled}
    raws = {r["sys_id"]: r["short_description"] for r in records.query("", "sys_id,short_description")}
    assert raws[missing] == "" and raws[empty] == ""


@pytest.mark.assumption("A-10")
def test_isempty_on_references_and_dates(records):
    missing = records.create(short_description="r")
    assert missing in records.match("assigned_toISEMPTY")
    assert missing not in records.match("assigned_toISNOTEMPTY")
    assert missing in records.match("closed_atISEMPTY")
    assert missing not in records.match("closed_atISNOTEMPTY")


@pytest.mark.assumption("A-10")
def test_not_equal_is_a_superset_and_empties(records, observe):
    """DuckDB drops NULLs from <>; the instance may or may not return them, but never fewer rows."""
    a = records.create(short_description="a")
    b = records.create(short_description="b")
    empty = records.create(description="no short description")
    got = records.match("short_description!=a")
    assert b in got and a not in got
    observe("A-10.ne_string_returns_empty", empty in got)
    dated = records.create(short_description="a", closed_at="2026-01-02 03:04:05")
    got = records.match("closed_at!=2026-01-02 03:04:06")
    assert dated in got
    observe("A-10.ne_datetime_returns_empty", b in got)


@pytest.mark.assumption("A-10")
def test_boolean_equality_never_returns_empty_values(records):
    """active = false is pushed as EXACT, so no row with an empty wire value may match."""
    on = records.create(short_description="t", active="true")
    for q in ("active=true", "active=false"):
        rows = records.query(q, "sys_id,active")
        want = q.split("=")[1]
        assert all(r["active"] == want for r in rows), f"{q} returned another wire value"
    assert on in records.match("active=true")


@pytest.mark.assumption("A-10")
def test_integer_comparisons_never_return_empty_values(records, client):
    r = client.get("/api/now/table/sys_dictionary", params={
        "sysparm_query": "max_length<10", "sysparm_fields": "max_length", "sysparm_limit": 500})
    assert all(x["max_length"] != "" and int(x["max_length"]) < 10 for x in r.json()["result"])


# --- A-11: no escaping -----------------------------------------------------------------------------
@pytest.mark.assumption("A-11")
def test_a_comma_splits_an_in_list(records):
    comma = records.create(short_description="red,green")
    red = records.create(short_description="red")
    got = records.match("short_descriptionINred,green")
    assert red in got and comma not in got


@pytest.mark.assumption("A-11")
def test_a_comma_is_literal_in_equality(records):
    comma = records.create(short_description="red,green")
    records.create(short_description="red")
    assert records.match("short_description=red,green") == {comma}


@pytest.mark.assumption("A-11")
def test_literals_the_instance_interprets(records, observe):
    """Why the translator never sends NULL or javascript: (harmless expression: today's date)."""
    null = records.create(short_description="NULL")
    script = records.create(short_description="javascript:gs.beginningOfToday()")
    observe("A-11.NULL_literal_matches_the_text", null in records.match("short_description=NULL"))
    observe("A-11.javascript_literal_matches_the_text",
            script in records.match("short_description=javascript:gs.beginningOfToday()"))


# --- A-5 / A-12: combinators and keyset order -------------------------------------------------------
@pytest.mark.assumption("A-5")
def test_or_binds_tighter_than_and(records):
    a = records.create(short_description="a", impact="1")
    b = records.create(short_description="b", impact="3")
    records.create(short_description="c", impact="1")
    assert records.match("short_description=a^ORshort_description=b") == {a, b}
    assert records.match("short_description=a^ORshort_description=b^impact=1") == {a}


@pytest.mark.assumption("A-12")
def test_keyset_paging_visits_every_row_once(records):
    ids = sorted(records.create(short_description=f"row {i}") for i in range(7))
    seen, last = [], ""
    while True:
        q = (f"sys_id>{last}^" if last else "") + "ORDERBYsys_id"
        page = records.query(q, sysparm_limit=3)
        if not page:
            break
        seen += [r["sys_id"] for r in page]
        last = seen[-1]
    assert seen == ids


@pytest.mark.assumption("A-12")
def test_link_header_tells_whether_a_page_is_the_last(records):
    """Without a count, rel=next must be present whenever rows follow: the scan ends on its absence."""
    for i in range(5):
        records.create(short_description=f"row {i}")

    def link(limit):
        r = records.client.get("/api/now/table/incident", params={
            "sysparm_query": f"correlation_id={records.tag}^ORDERBYsys_id", "sysparm_fields": "sys_id",
            "sysparm_limit": limit, "sysparm_no_count": "true"})
        return r.headers.get("Link", "")
    assert 'rel="next"' in link(2)
    short = link(50)  # an absent header is fine: the scan then reads until an empty page
    assert short == "" or 'rel="next"' not in short


@pytest.mark.assumption("A-1")
def test_limit_above_the_instance_maximum(client, observe):
    r = client.get("/api/now/table/sys_dictionary", params={
        "sysparm_limit": 10001, "sysparm_fields": "sys_id", "sysparm_no_count": "true"})
    observe("A-1.limit_10001_is_accepted", r.status_code == 200)
