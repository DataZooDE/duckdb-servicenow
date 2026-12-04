"""Stored rows → Table API wire JSON (raw, display, or both)."""

from __future__ import annotations

import datetime as dt
from decimal import Decimal
from typing import Any

from . import registry
from .store import Store


def raw_string(f: registry.Field, v: Any) -> str:
    if v is None:
        return ""
    if isinstance(v, bool):
        return "true" if v else "false"
    if f.internal_type == "glide_duration":
        return (dt.datetime(1970, 1, 1) + dt.timedelta(seconds=int(v))).strftime("%Y-%m-%d %H:%M:%S")
    if isinstance(v, dt.datetime):
        return v.strftime("%Y-%m-%d %H:%M:%S")
    if isinstance(v, dt.date):
        return v.isoformat()
    if isinstance(v, float):
        return repr(v).removesuffix(".0") if v == int(v) else repr(v)
    if isinstance(v, Decimal):
        return format(v, "f")
    return str(v)


def _duration_display(seconds: int) -> str:
    d, rem = divmod(int(seconds), 86400)
    h, rem = divmod(rem, 3600)
    m, s = divmod(rem, 60)
    parts = [(d, "Day"), (h, "Hour"), (m, "Minute"), (s, "Second")]
    out = [f"{n} {u}{'s' if n != 1 else ''}" for n, u in parts if n]
    return " ".join(out)


def display_string(f: registry.Field, v: Any, refs: dict[str, dict[str, str]]) -> str:
    if v is None:
        return ""
    t = f.internal_type
    if f.choices:
        return f.choice_label(raw_string(f, v))
    if t == "reference":
        return refs.get(f.reference, {}).get(v, "")
    if t == "glide_list" and f.reference:
        names = refs.get(f.reference, {})
        return ", ".join(names.get(i, i) for i in str(v).split(",") if i)
    if t in ("integer", "longint") and not isinstance(v, bool):
        return f"{int(v):,}"
    if t == "currency":
        return f"${Decimal(v):,.2f}"
    if t == "glide_duration":
        return _duration_display(v)
    return raw_string(f, v)


class Renderer:
    def __init__(self, store: Store, table: str, base_url: str, display: str = "false",
                 exclude_link: bool = False, fields: list[str] | None = None, visible=lambda table, rows: rows) -> None:
        self.store = store
        self.table = table
        self.visible = visible
        self.base = base_url.rstrip("/")
        self.display = display.lower() if display else "false"
        self.exclude_link = exclude_link
        fmap = registry.field_map(table)
        self.walked = [n for n in fields or [] if "." in n]  # reference.field[.field ...], answered under its path
        if fields:
            # unknown names are silently omitted, as on an instance
            self.fields = [fmap[n] for n in fields if n in fmap]
        else:
            self.fields = list(fmap.values())

    def _refs(self, rows: list[dict[str, Any]]) -> dict[str, dict[str, str]]:
        if self.display == "false":
            return {}
        wanted: dict[str, set[str]] = {}
        for f in self.fields:
            if f.reference and f.internal_type in ("reference", "glide_list"):
                ids = wanted.setdefault(f.reference, set())
                for r in rows:
                    v = r.get(f.name)
                    if v:
                        ids.update(str(v).split(",") if f.internal_type == "glide_list" else [v])
        return {t: self.store.displays(t, ids) for t, ids in wanted.items()}

    def _link(self, f: registry.Field, v: str) -> str:
        return f"{self.base}/api/now/table/{f.reference}/{v}"

    def render(self, rows: list[dict[str, Any]]) -> list[dict[str, Any]]:
        refs = self._refs(rows)
        out = [self._one(r, refs) for r in rows]
        for path in self.walked:
            for row, shown in zip(rows, out):
                shown[path] = self._walk(row, path)
        return out

    def _walk(self, row: dict[str, Any], path: str) -> str:
        """Raw value at the end of a dot-walk; empty when a record on the way is missing or hidden."""
        table, cur = self.table, row
        *hops, leaf = path.split(".")
        for name in hops:
            f = registry.field_map(table).get(name)
            if f is None or not f.reference or not cur.get(name):
                return ""
            table, found = f.reference, self.store.get(f.reference, cur[name])
            if found is None or not self.visible(table, [found]):
                return ""
            cur = found
        f = registry.field_map(table).get(leaf)
        return raw_string(f, cur.get(leaf)) if f else ""

    def _one(self, row: dict[str, Any], refs: dict[str, dict[str, str]]) -> dict[str, Any]:
        out: dict[str, Any] = {}
        for f in self.fields:
            v = row.get(f.name)
            raw = raw_string(f, v)
            is_ref = f.internal_type == "reference" and bool(raw)
            link = not self.exclude_link and is_ref
            if self.display == "false":
                out[f.name] = {"link": self._link(f, raw), "value": raw} if link else raw
            elif self.display == "true":
                disp = display_string(f, v, refs)
                out[f.name] = {"display_value": disp, "link": self._link(f, raw)} if link else disp
            else:  # all
                cell = {"display_value": display_string(f, v, refs), "value": raw}
                if link:
                    cell["link"] = self._link(f, raw)
                out[f.name] = cell
        return out
