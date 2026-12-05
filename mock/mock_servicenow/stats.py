"""Aggregate API (/api/now/stats/<table>), as observed on a PDI (contract/test_aggregate_assumptions.py)."""

from __future__ import annotations

from dataclasses import replace
from typing import Any

from . import registry
from .query import QueryError, _resolve, compile_query
from .serialize import display_string, raw_string
from .store import Store, q

AGGS = ("sum", "avg", "min", "max")
HAVING_OPS = {">": ">", "<": "<", "=": "=", "!=": "<>", ">=": ">=", "<=": "<="}
AVG_DECIMALS = {"integer": 4, "longint": 4, "currency": 8}


class StatsError(Exception):
    def __init__(self, status: int, message: str, detail: str | None = None) -> None:
        super().__init__(message)
        self.status, self.message, self.detail = status, message, detail


def _fields(table: str, csv: str | None) -> list[registry.Field]:
    """Also dot-walked ones (opened_by.department), named by their path."""
    out: list[registry.Field] = []
    for name in (n.strip() for n in (csv or "").split(",") if n.strip()):
        try:
            f = replace(_resolve(table, name)[1], name=name)
        except QueryError:
            raise StatsError(403, "Insufficient rights to aggregate records",
                             "Field(s) present in the aggregation do not have report view permission") from None
        if f not in out:
            out.append(f)
    return out


def _col(table: str, f: registry.Field) -> str:
    hops, _ = _resolve(table, f.name)
    sql, names = "", f.name.split(".")
    for name, (_, ref) in zip(names[1:], hops):
        outer = sql or f"{q(registry.physical_table(table))}.{q(names[0])}"
        sql = f"(SELECT {q(name)} FROM {q(registry.physical_table(ref.reference))} AS r WHERE r.sys_id = {outer})"
    return sql or q(f.name)


def _duration(seconds: int) -> str:
    days, rest = divmod(int(seconds), 86400)
    return (f"{days} " if days else "") + f"{rest // 3600:02d}:{rest // 60 % 60:02d}:{rest % 60:02d}"


def _fmt(agg: str, f: registry.Field, v: Any) -> str:
    if v is None:
        return ""
    if f.internal_type == "glide_duration":
        return _duration(v)
    if agg == "avg":
        return f"{float(v):.{AVG_DECIMALS.get(f.internal_type, 6)}f}"
    if agg == "sum" and f.internal_type in ("integer", "longint"):
        return str(int(v))
    return raw_string(f, v)


def _expr(table: str, agg: str, f: registry.Field) -> str:
    if agg in ("sum", "avg") and f.internal_type not in registry.NUMERIC:
        return "0"  # no error: the sum of a text is "0"
    if agg in ("min", "max") and f.internal_type == "reference":  # compares and returns the display value
        target = f.reference or ""
        return (f"(SELECT {agg}({q(registry.display_field(target))}) FROM {q(registry.physical_table(target))} "
                f"WHERE sys_id IN (SELECT unnest(list({q(f.name)}))))")
    return f"{agg}({_col(table, f)})"


def run(store: Store, table: str, args: dict[str, str], strict: bool = True) -> Any:
    wanted = {a: _fields(table, args.get(f"sysparm_{a}_fields")) for a in AGGS}
    group = sorted(_fields(table, args.get("sysparm_group_by")), key=lambda f: f.name)  # not in the order asked for
    count = (args.get("sysparm_count") or "").lower() == "true"
    display = (args.get("sysparm_display_value") or "false").lower()
    if not count and not any(wanted.values()):
        raise StatsError(400, "No request parameter for aggregate operation specified", "Supported Aggregate Parameters are: "
                         "sysparm_avg_fields,sysparm_min_fields,sysparm_max_fields,sysparm_sum_fields,sysparm_count")
    cq = compile_query(table, args.get("sysparm_query"), strict)

    keys: list[tuple[str, registry.Field | None]] = [("count", None)]
    keys += [(a, f) for a in AGGS for f in wanted[a]]
    # the database compares text without case and accents, so such values are one group
    by = [f"strip_accents(lower({_col(table, f)}))" if f.internal_type in registry.STRINGY else _col(table, f) for f in group]
    by = [f"nullif({b}, '')" if f.internal_type in registry.STRINGY else b for b, f in zip(by, group)]
    sel = [f"first({_col(table, f)} ORDER BY sys_id)" for f in group]
    sel += ["count(*)" if f is None else _expr(table, a, f) for a, f in keys]

    having_sql, having_params = "", []
    if args.get("sysparm_having"):
        parts = args["sysparm_having"].split("^")
        if len(parts) != 4:
            raise StatsError(400, "Invalid HAVING clause: wrong number of arguments", f"Expected 4 but got {len(parts)}")
        agg, fname, op, value = parts
        if agg.lower() not in ("count",) + AGGS or op not in HAVING_OPS:
            raise StatsError(400, "Invalid HAVING clause", args["sysparm_having"])
        expr = "count(*)" if agg.lower() == "count" else _expr(table, agg.lower(), _fields(table, fname)[0])
        having_sql = f" HAVING {expr} {HAVING_OPS[op]} ?"
        having_params = [float(value)]

    cf, cp = store.class_filter(table)
    sql = f"SELECT {', '.join(sel)} FROM {q(registry.physical_table(table))} WHERE {cf} AND ({cq.where})"
    if group:
        sql += f" GROUP BY {', '.join(by)}{having_sql} ORDER BY {', '.join(b + ' NULLS FIRST' for b in by)}"
    with store.lock:
        rows = store.con.execute(sql, [*cp, *cq.params, *having_params]).fetchall()

    def stats(vals: tuple) -> dict[str, Any]:
        out: dict[str, Any] = {}
        for (agg, f), v in zip(keys, vals):
            if agg == "count":
                if count:
                    out["count"] = str(v)
            else:
                out.setdefault(agg, {})[f.name] = _fmt(agg, f, v)
        return out

    if not group:
        return {"stats": stats(rows[0])}

    refs: dict[str, dict[str, str]] = {}
    if display != "false":
        for i, f in enumerate(group):
            if f.internal_type == "reference" and f.reference:
                refs[f.reference] = store.displays(f.reference, {r[i] for r in rows if r[i]})
    result = []
    for r in rows:
        gb = []
        for i, f in enumerate(group):
            cell = {"field": f.name, "value": raw_string(f, r[i])}
            if display == "all":
                cell["display_value"] = display_string(f, r[i], refs)
            elif display == "true":
                cell["value"] = display_string(f, r[i], refs)
            gb.append(cell)
        result.append({"stats": stats(r[len(group):]), "groupby_fields": gb})
    return result
