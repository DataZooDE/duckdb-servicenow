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
    sys_id = records.create(short_description="dt", work_start=wire)
    assert records.query(f"sys_id={sys_id}", "work_start")[0]["work_start"] == wire


@pytest.mark.assumption("A-6")
def test_date_time_literals_in_queries_are_utc(records, observe, target):
    """Pushed as EXACT: a literal must mean the same instant as the stored wire value."""
    sys_id = records.create(short_description="dt", work_start="2026-07-01 12:00:00")
    cell = records.query(f"sys_id={sys_id}", "work_start", sysparm_display_value="all")[0]["work_start"]
    # a user in UTC cannot tell UTC literals from user-time literals
    not_utc = "12:00:00" not in cell["display_value"]
    observe("env.test_user_is_not_utc", not_utc)
    assert records.match("work_start=2026-07-01 12:00:00") == {sys_id}
    assert records.match("work_start>=2026-07-01 12:00:00") == {sys_id}
    assert records.match("work_start<=2026-07-01 12:00:00") == {sys_id}
    assert records.match("work_start>2026-07-01 12:00:00") == set()
    assert records.match("work_start<2026-07-01 12:00:00") == set()
    assert records.match("work_start>2026-07-01 11:59:59") == {sys_id}
    if target == "pdi" and not not_utc:
        pytest.skip("INCONCLUSIVE: the PDI user's time zone is UTC; set it to Europe/Berlin and run again")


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
    dated = records.create(short_description="a", work_start="2026-01-02 03:04:05")
    got = records.match("work_start!=2026-01-02 03:04:06")
    assert dated in got
    observe("A-10.ne_datetime_returns_empty", b in got)


@pytest.mark.assumption("A-10")
def test_boolean_equality(records, observe):
    """active = true is pushed as EXACT; active = false only as SUPERSET because of empty values."""
    on = records.create(short_description="t", knowledge="true")
    off = records.create(short_description="f", knowledge="false")
    raws = {r["sys_id"]: r["knowledge"] for r in records.query("", "sys_id,knowledge")}
    assert raws == {on: "true", off: "false"}, "the records did not keep their values: the check would be vacuous"
    assert records.match("knowledge=true") == {on}
    assert records.match("knowledge=false") >= {off}
    observe("A-10.boolean_false_is_exact", records.match("knowledge=false") == {off})


@pytest.mark.assumption("A-10")
def test_empty_booleans_and_integers(client, observe):
    """Out-of-the-box metadata has rows with empty values; none may match a pushed comparison."""
    def rows(table, query, field):
        r = client.get(f"/api/now/table/{table}", params={
            "sysparm_query": query, "sysparm_fields": field, "sysparm_limit": 1000})
        assert r.status_code == 200
        return [x[field] for x in r.json()["result"]]
    for op, keep in {"=": lambda v: v == 40, "<": lambda v: v < 40, "<=": lambda v: v <= 40, ">": lambda v: v > 40,
                     ">=": lambda v: v >= 40}.items():
        got = rows("sys_dictionary", f"name=incident^ORname=task^max_length{op}40", "max_length")
        everything = rows("sys_dictionary", "name=incident^ORname=task", "max_length")
        assert sorted(got) == sorted(v for v in everything if v != "" and keep(int(v))), op
    falses = rows("sys_dictionary", "name=incident^ORname=task^mandatory=false", "mandatory")
    observe("A-10.empty_boolean_matches_false", "" in falses)


@pytest.mark.assumption("A-6")
def test_date_comparisons(client):
    """glide_date against a literal: the table and field exist out of the box and on the mock."""
    pytest.skip("NOT VERIFIED: no out-of-the-box incident field is a glide_date; DATE is pushed as SUPERSET")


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


@pytest.mark.assumption("A-11")
def test_characters_with_a_possible_meaning(records, observe):
    """% and _ are sent; edge spaces and backslashes are not until this has run against an instance."""
    values = {"percent": "100% sure", "underscore": "a_b", "backslash": "c:\\temp", "trailing": "tail ", "leading": " head"}
    ids = {k: records.create(short_description=v) for k, v in values.items()}
    stored = {r["sys_id"]: r["short_description"] for r in records.query("", "sys_id,short_description")}
    for name in ("percent", "underscore"):
        for op in ("=", "IN", "LIKE", "STARTSWITH"):
            assert ids[name] in records.match(f"short_description{op}{values[name]}"), f"{name} {op}"
    for name in ("backslash", "trailing", "leading"):
        observe(f"A-11.{name}_is_stored_verbatim", stored[ids[name]] == values[name])
        for op in ("=", "IN", "LIKE"):
            observe(f"A-11.{name}_matches_{op}", ids[name] in records.match(f"short_description{op}{values[name]}"))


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
def test_what_tells_the_end_of_a_scan(records):
    """Without a count: no Link header, and X-Total-Count is this page's rows before ACLs. The scan ends on 0."""
    for i in range(5):
        records.create(short_description=f"row {i}")

    def page(limit, offset=0, **kw):
        r = records.client.get("/api/now/table/incident", params={
            "sysparm_query": f"correlation_id={records.tag}^ORDERBYsys_id", "sysparm_fields": "sys_id",
            "sysparm_limit": limit, "sysparm_offset": offset} | kw)
        return r.headers.get("Link"), r.headers.get("X-Total-Count")
    quiet = {"sysparm_no_count": "true"}
    assert page(2, **quiet) == (None, "2")
    assert page(50, **quiet) == (None, "5")
    assert page(2, 4, **quiet) == (None, "1")
    assert page(2, 5, **quiet) == (None, "0")
    link, total = page(2)
    assert total == "5" and 'rel="next"' in link


@pytest.mark.assumption("A-1")
def test_limit_above_the_instance_maximum(client, observe):
    r = client.get("/api/now/table/sys_dictionary", params={
        "sysparm_limit": 10001, "sysparm_fields": "sys_id", "sysparm_no_count": "true"})
    observe("A-1.limit_10001_is_accepted", r.status_code == 200)
