"""Aggregate API (/api/now/stats/<table>)."""

from __future__ import annotations

from typing import Any

from . import registry
from .query import QueryError, compile_query
from .serialize import display_string, raw_string
from .store import Store, q

AGGS = ("sum", "avg", "min", "max")
HAVING_OPS = {">": ">", "<": "<", "=": "=", "!=": "<>", ">=": ">=", "<=": "<="}


def _fields(table: str, csv: str | None) -> list[registry.Field]:
    if not csv:
        return []
    fmap = registry.field_map(table)
    out = []
    for name in (n.strip() for n in csv.split(",") if n.strip()):
        if name not in fmap:
            raise QueryError(f"Unknown field {name} in table {table}")
        out.append(fmap[name])
    return out


def _fmt(agg: str, f: registry.Field, v: Any) -> str:
    if v is None:
        return ""
    if agg == "avg":
        return f"{float(v):.4f}"
    if agg == "sum" and f.internal_type in ("integer", "longint", "glide_duration"):
        return str(int(v))
    return raw_string(f, v)


def run(store: Store, table: str, args: dict[str, str]) -> Any:
    cq = compile_query(table, args.get("sysparm_query"))
    wanted = {a: _fields(table, args.get(f"sysparm_{a}_fields")) for a in AGGS}
    for a in ("sum", "avg"):
        for f in wanted[a]:
            if f.internal_type not in registry.NUMERIC:
                raise QueryError(f"Field {f.name} is not numeric")
    group = _fields(table, args.get("sysparm_group_by"))
    count = (args.get("sysparm_count") or "").lower() == "true"
    display = (args.get("sysparm_display_value") or "false").lower()

    sel: list[str] = [q(f.name) for f in group]
    keys: list[tuple[str, registry.Field | None]] = []
    sel.append("count(*)")
    keys.append(("count", None))
    for a in AGGS:
        for f in wanted[a]:
            sel.append(f"{a}({q(f.name)})")
            keys.append((a, f))

    having_sql, having_params = "", []
    if args.get("sysparm_having"):
        parts = args["sysparm_having"].split("^")
        if len(parts) != 4 or parts[0] not in ("count",) + AGGS or parts[2] not in HAVING_OPS:
            raise QueryError(f"Invalid sysparm_having {args['sysparm_having']}")
        agg, fname, op, value = parts
        expr = "count(*)" if agg == "count" else f"{agg}({q(_fields(table, fname)[0].name)})"
        having_sql = f" HAVING {expr} {HAVING_OPS[op]} ?"
        having_params = [float(value)]

    cf, cp = store.class_filter(table)
    sql = f"SELECT {', '.join(sel)} FROM {q(registry.physical_table(table))} WHERE {cf} AND ({cq.where})"
    if group:
        cols = ", ".join(q(f.name) for f in group)
        sql += f" GROUP BY {cols}{having_sql} ORDER BY {cols} NULLS FIRST"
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
            if display != "false":
                cell["display_value"] = display_string(f, r[i], refs)
            gb.append(cell)
        result.append({"stats": stats(r[len(group):]), "groupby_fields": gb})
    return result
