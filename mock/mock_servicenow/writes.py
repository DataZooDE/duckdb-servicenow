"""Turn a Table API request body into stored values, as an instance would."""

from __future__ import annotations

from typing import Any

from . import registry
from .query import QueryError, convert
from .store import Store, now


def _resolve_display(store: Store, f: registry.Field, value: str) -> Any:
    if f.internal_type == "reference" and f.reference:
        if store.get(f.reference, value) is not None:
            return value  # a sys_id is accepted as well
        dfield = registry.display_field(f.reference)
        rows = store.select(f.reference, f'lower("{dfield}") = lower(?)', [value], limit=1)
        if not rows:
            raise QueryError(f"No {f.reference} record with display value '{value}'")
        return rows[0]["sys_id"]
    if f.choices:
        for v, label in f.choices:
            if label.lower() == value.lower():
                return convert(f, v)
    return convert(f, value) if f.internal_type not in registry.STRINGY else value


def prepare(store: Store, table: str, body: dict[str, Any], *, inserting: bool,
            input_display: bool) -> tuple[dict[str, Any], dict[str, str]]:
    """Return (column values, journal entries). Unknown and read-only fields are ignored."""
    fmap = registry.field_map(table)
    values: dict[str, Any] = {}
    journals: dict[str, str] = {}
    for name, raw in body.items():
        f = fmap.get(name)
        if f is None:
            continue
        if name == "sys_id":
            if inserting and raw:
                values["sys_id"] = str(raw)
            continue
        if f.read_only or name == "sys_class_name":
            continue
        if f.internal_type == "journal_input":
            if raw not in (None, ""):
                journals[name] = str(raw)
            continue
        if raw is None or raw == "":
            values[name] = None
            continue
        if isinstance(raw, bool):
            raw = "true" if raw else "false"
        raw = str(raw)
        if input_display:
            values[name] = _resolve_display(store, f, raw)
        elif f.internal_type in registry.STRINGY:
            values[name] = raw
        else:
            values[name] = convert(f, raw)
    return values, journals


def write_journals(store: Store, table: str, sys_id: str, journals: dict[str, str], user: str) -> None:
    for element, value in journals.items():
        store.insert("sys_journal_field", {"name": table, "element": element, "element_id": sys_id,
                                           "value": value, "sys_created_on": now()}, user=user)
        row = store.get(table, sys_id) or {}
        store.audit(row.get("sys_class_name", table), sys_id, element, "JOURNAL FIELD ADDITION", value,
                    row.get("sys_mod_count", 0), user)
