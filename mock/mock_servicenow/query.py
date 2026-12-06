"""Encoded query → typed SQL.

Grammar: groups separated by ^NQ are OR'ed; inside a group, terms separated by
^ are AND'ed, and a term prefixed with OR joins the term before it with OR.
ORDERBY<field> / ORDERBYDESC<field> terms set the sort order.

String comparisons ignore case and accents, as observed on a PDI (A-9). A value that starts with
"javascript:" is evaluated, so it does not match its own text; IN drops a leading space of an item (A-11).
In strict mode an unknown field or operator raises QueryError; a real instance
silently drops the condition, which would hide pushdown bugs in tests.
"""

from __future__ import annotations

import datetime as dt
import re
import unicodedata
from dataclasses import dataclass, field
from typing import Any

from . import registry
from .store import q


ESCAPED = "\x01"  # "^^" in a query is a "^" in a value


class QueryError(Exception):
    pass


OPERATORS = [
    "ISNOTEMPTY", "ISEMPTY", "EMPTYSTRING", "ANYTHING",
    "NOT IN", "NOT LIKE", "NSAMEAS", "SAMEAS",
    "STARTSWITH", "ENDSWITH", "BETWEEN", "LIKE", "IN",
    "!=", ">=", "<=", "=", ">", "<",
]
_COND = re.compile(r"^\s*([a-z0-9_.]+)\s*(" + "|".join(re.escape(o) for o in OPERATORS) + r")(.*)$", re.S)
_DATEGEN = re.compile(r"^javascript:gs\.dateGenerate\('(\d{4}-\d{2}-\d{2})','(\d{2}:\d{2}:\d{2})'\)$")


@dataclass
class Compiled:
    where: str = "TRUE"
    params: list[Any] = field(default_factory=list)
    order: list[tuple[str, bool]] = field(default_factory=list)  # (column, desc)

    def order_sql(self) -> str:
        parts = [f"{q(c)} {'DESC NULLS LAST' if d else 'ASC NULLS FIRST'}" for c, d in self.order]
        return ", ".join(parts + ["sys_id"])


# reference currency USD; EUR as measured on a PDI (12.50 EUR read back as 13.5013, 2026-12-06)
RATES = {"USD": 1.0, "EUR": 1.080104}


def currency_amount(raw: str) -> float:
    """'12.5' (the instance's currency) or 'EUR;12.5', in the reference currency; anything else is 0, as an instance stores it."""
    code, _, amount = raw.rpartition(";")
    try:
        return round(float(amount) * RATES.get(code or "USD", 1.0), 4)
    except ValueError:
        return 0.0


def convert(f: registry.Field, raw: str) -> Any:
    t = f.internal_type
    try:
        if t == "boolean":
            low = raw.lower()
            if low in ("true", "1"):
                return True
            if low in ("false", "0"):
                return False
            raise ValueError(raw)
        if t == "glide_duration" and "-" in raw[1:]:  # the wire format: an offset from the epoch
            return int((dt.datetime.fromisoformat(raw) - dt.datetime(1970, 1, 1)).total_seconds())
        if t in ("integer", "longint", "glide_duration"):
            return int(raw)
        if t == "currency":
            return currency_amount(raw)
        if t in ("decimal", "float"):
            return float(raw)
        if t in registry.TEMPORAL:
            m = _DATEGEN.match(raw)
            if m:
                raw = f"{m.group(1)} {m.group(2)}"
            if t == "glide_date":
                return dt.date.fromisoformat(raw[:10])
            return dt.datetime.fromisoformat(raw) if len(raw) > 10 else dt.datetime.fromisoformat(raw + " 00:00:00")
    except ValueError:
        raise QueryError(f"Invalid value '{raw}' for field {f.name} of type {t}") from None
    return raw


def _resolve(table: str, path: str) -> tuple[list[tuple[str, registry.Field]], registry.Field]:
    """Walk a (possibly dot-walked) field path. Returns the reference hops and the leaf field."""
    hops = []
    cur = table
    parts = path.split(".")
    for i, name in enumerate(parts):
        f = registry.field_map(cur).get(name)
        if f is None:
            raise QueryError(f"Unknown field {name} in table {cur}")
        if i == len(parts) - 1:
            return hops, f
        if f.internal_type != "reference" or not f.reference:
            raise QueryError(f"Field {name} in table {cur} is not a reference")
        hops.append((cur, f))
        cur = f.reference
    raise QueryError(f"Empty field path in {table}")


def _leaf_sql(f: registry.Field, op: str, value: str) -> tuple[str, list[Any]]:
    col = q(f.name)
    stringy = f.internal_type in registry.STRINGY
    lhs = f"strip_accents(lower({col}))" if stringy else col

    def text(v: str) -> str:
        if v.lower().startswith("javascript:"):
            return "\x00evaluated"
        low = unicodedata.normalize("NFD", v.lower())
        return "".join(ch for ch in low if not unicodedata.combining(ch))

    def val(v: str) -> Any:
        if f.internal_type == "boolean" and v.lower() not in ("true", "1", "false", "0"):
            return False  # an instance compares any other text as false ("true^" too, measured 2026-12-05)
        return text(v) if stringy else convert(f, v)

    if op == "ISEMPTY":
        return (f"({col} IS NULL OR {col} = '')" if stringy else f"{col} IS NULL"), []
    if op == "ISNOTEMPTY":
        return (f"({col} IS NOT NULL AND {col} <> '')" if stringy else f"{col} IS NOT NULL"), []
    if op == "EMPTYSTRING":
        return f"{col} = ''", []
    if op == "ANYTHING":
        return "TRUE", []
    if op in ("SAMEAS", "NSAMEAS"):
        raise QueryError(f"Operator {op} is not supported by the mock")
    if op in ("=", "!=") and value == "":
        sql = f"({col} IS NULL OR {col} = '')" if stringy else f"{col} IS NULL"
        return (sql if op == "=" else f"NOT {sql}"), []
    if op in ("=", "!=", ">", ">=", "<", "<="):
        sqlop = "<>" if op == "!=" else op
        return f"{lhs} {sqlop} ?", [val(value)]
    if op in ("IN", "NOT IN"):
        items = [val(v.lstrip(" ")) for v in value.split(",")]
        ph = ", ".join("?" for _ in items)
        return (f"{lhs} IN ({ph})" if op == "IN" else f"{lhs} NOT IN ({ph})"), items
    if op in ("LIKE", "NOT LIKE", "STARTSWITH", "ENDSWITH"):
        if not stringy:
            lhs = f"strip_accents(lower(CAST({col} AS VARCHAR)))"
        fn = {"LIKE": "contains", "NOT LIKE": "contains", "STARTSWITH": "starts_with", "ENDSWITH": "ends_with"}[op]
        sql = f"{fn}({lhs}, ?)"
        if op == "NOT LIKE":
            sql = f"({col} IS NULL OR NOT {sql})"
        return sql, [text(value)]
    if op == "BETWEEN":
        lo, sep, hi = value.partition("@")
        if not sep:
            raise QueryError(f"BETWEEN needs a@b, got '{value}'")
        return f"{lhs} BETWEEN ? AND ?", [val(lo), val(hi)]
    raise QueryError(f"Unsupported operator {op}")


def _cond_sql(table: str, term: str) -> tuple[str, list[Any]]:
    m = _COND.match(term)
    if not m:
        raise QueryError(f"Invalid query condition '{term}'")
    path, op, value = m.group(1), m.group(2), m.group(3).replace(ESCAPED, "^")
    if _resolve(table, path)[1].internal_type not in registry.STRINGY:
        value = value.strip()
    hops, leaf = _resolve(table, path)
    sql, params = _leaf_sql(leaf, op, value)
    # wrap from the innermost hop outwards: ref IN (SELECT sys_id FROM target WHERE ...)
    for owner, ref in reversed(hops):
        target = ref.reference
        classes = registry.descendants(target)
        sql = (f"{q(ref.name)} IN (SELECT sys_id FROM {q(registry.physical_table(target))} "
               f"WHERE sys_class_name IN ({', '.join('?' for _ in classes)}) AND {sql})")
        params = [*classes, *params]
    return sql, params


def compile_query(table: str, encoded: str | None, strict: bool = True) -> Compiled:
    """strict=False: leave out conditions that are not understood, as an instance does."""
    out = Compiled()
    if not encoded:
        return out
    group_sqls: list[str] = []
    # a bare NQ (nothing before the next '^') starts no group: an instance ignores it (measured 2026-12-05)
    # and an NQ in front of the first condition joins nothing
    normal = re.sub(r"^\s*NQ", "", re.sub(r"\^\s*NQ\s*(?=\^|$)", "", encoded.replace("^^", ESCAPED)))
    for group in normal.split("^NQ"):
        clauses: list[list[str]] = []  # AND of OR-lists
        for term in (t.lstrip() for t in group.split("^")):
            if term.strip() in ("", "EQ") or term.startswith("GROUPBY"):
                continue
            if term.startswith("ORDERBYDESC"):
                _, f = _resolve(table, term[len("ORDERBYDESC"):].strip())
                out.order.append((f.name, True))
                continue
            if term.startswith("ORDERBY"):
                _, f = _resolve(table, term[len("ORDERBY"):].strip())
                out.order.append((f.name, False))
                continue
            alternative = term.startswith("OR") and bool(clauses)
            try:
                sql, params = _cond_sql(table, term[2:] if alternative else term)
            except QueryError:
                if strict:
                    raise
                continue
            if alternative:
                clauses[-1].append(sql)
            else:
                clauses.append([sql])
            out.params.extend(params)
        if clauses:
            group_sqls.append(" AND ".join("(" + " OR ".join(c) + ")" for c in clauses))
    if group_sqls:
        out.where = " OR ".join(f"({g})" for g in group_sqls)
    return out
