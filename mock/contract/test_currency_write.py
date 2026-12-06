"""A-26: how the Table API takes a currency value (docs/design/writes.md, docs/assumptions.md). On the instance only: the mock follows
what this shows. Tagged alm_asset records (asset_tag duckdb-sn-test:...), deleted at the end."""

from __future__ import annotations

import re
import secrets

import pytest

ASSET = "/api/now/table/alm_asset"
TAG = "duckdb-sn-test:"


@pytest.fixture
def assets(client, target):
    if target != "pdi":
        pytest.skip("measured on the instance; the mock implements the result")
    made: list[str] = []

    def create(cost: str | None) -> tuple[int, str | None]:
        body = {"asset_tag": TAG + secrets.token_hex(6), "display_name": "duckdb-sn-test currency"}
        if cost is not None:
            body["cost"] = cost
        r = client.post(ASSET, json=body, params={"sysparm_fields": "sys_id"})
        if r.status_code == 201:
            made.append(r.json()["result"]["sys_id"])
            return 201, made[-1]
        return r.status_code, None
    yield create
    for sys_id in made:
        client.delete(f"{ASSET}/{sys_id}")


def read(client, sys_id: str) -> tuple[str, str, str]:
    raw = client.get(f"{ASSET}/{sys_id}", params={"sysparm_fields": "cost", "sysparm_display_value": "false"}).json()["result"]["cost"]
    shown = client.get(f"{ASSET}/{sys_id}", params={"sysparm_fields": "cost", "sysparm_display_value": "true"}).json()["result"]["cost"]
    rows = client.get("/api/now/table/fx_currency_instance", params={
        "sysparm_query": f"id={sys_id}^field=cost", "sysparm_fields": "amount,currency,reference_amount,reference_currency",
        "sysparm_limit": 1}).json().get("result", [])
    fx = rows[0] if rows else {}
    # values only: a link names the instance, which never goes into the repository
    return raw, shown, {k: (v.get("value") if isinstance(v, dict) else v) for k, v in fx.items()}


@pytest.mark.assumption("A-26")
def test_currency_write_formats(client, assets, observe):
    status, plain = assets("12.50")
    if status == 403:
        observe("A-26.alm_asset.insert", 403)
        pytest.skip("the test user may not insert alm_asset: give it the role asset (or skip currency writes)")
    assert status == 201
    raw, shown, fx = read(client, plain)
    observe("A-26.plain.raw", raw)
    observe("A-26.plain.display", shown)
    observe("A-26.plain.fx", fx)

    status, coded = assets("EUR;12.50")
    assert status == 201
    raw, shown, fx = read(client, coded)
    observe("A-26.eur.raw", raw)
    observe("A-26.eur.display", shown)
    observe("A-26.eur.fx", fx)

    status, other = assets("USD;7")
    assert status == 201
    observe("A-26.usd.raw", read(client, other)[0])

    status, bad = assets("not money")
    observe("A-26.bad.status", status)
    if bad:
        observe("A-26.bad.raw", read(client, bad)[0])

    # what the extension reads must parse: "[CODE;]amount"
    assert re.fullmatch(r"([A-Z]{3};)?-?\d+(\.\d+)?", read(client, coded)[0])
