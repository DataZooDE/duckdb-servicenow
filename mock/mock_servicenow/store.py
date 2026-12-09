"""DuckDB-backed record store, one physical table per hierarchy root.

Every physical table carries a hidden sys_class_name column, so non-extendable
tables and hierarchies are queried the same way. Metadata tables are written
as ordinary records, generated from the registry.
"""

from __future__ import annotations

import contextlib
import datetime as dt
import hashlib
import secrets
import threading
from typing import Any, Iterable

import duckdb

from . import registry


def audit_text(v: Any) -> str | None:
    """A value as sys_audit stores it."""
    if v is None:
        return None
    if isinstance(v, bool):
        return "1" if v else "0"
    if isinstance(v, dt.datetime):
        return v.strftime("%Y-%m-%d %H:%M:%S")
    if isinstance(v, float) and v.is_integer():
        return str(int(v))
    return str(v)


def now() -> dt.datetime:
    return dt.datetime.now(dt.UTC).replace(tzinfo=None)


def stable_id(*parts: str) -> str:
    return hashlib.md5(":".join(parts).encode()).hexdigest()


def new_id() -> str:
    return secrets.token_hex(16)


def q(ident: str) -> str:
    return '"' + ident.replace('"', '""') + '"'


class Store:
    def __init__(self) -> None:
        self.files: dict[str, bytes] = {}
        self.seed_files: dict[str, bytes] = {}  # attachments of the seeded records
        self.lock = threading.RLock()
        self.con: duckdb.DuckDBPyConnection | None = None
        self._snapshot: list[str] = []
        self._added: list[tuple[str, registry.Field]] = []
        self.reset()

    # ---------------------------------------------------------------- setup
    def reset(self, seed: bool = True) -> None:
        """Restore the seeded state. The first call builds it; later calls copy a snapshot."""
        from . import seed as seed_mod

        with self.lock:
            self.files = dict(self.seed_files)  # attachment sys_id -> bytes
            for name in [n for n in registry.TABLES if n.startswith("u_synth_")]:
                del registry.TABLES[name]
            for table, f in self._added:
                registry.TABLES[table].fields.remove(f)
            self._added.clear()
            if self.con is not None and seed and self._snapshot:
                tables = [r[0] for r in self.con.execute(
                    "SELECT table_name FROM duckdb_tables() WHERE database_name = 'memory'").fetchall()]
                for t in tables:
                    self.con.execute(f"DROP TABLE memory.main.{q(t)}")
                for t in self._snapshot:
                    self.con.execute(f"CREATE TABLE memory.main.{q(t)} AS SELECT * FROM snap.main.{q(t)}")
                return
            if self.con is not None:
                self.con.close()
            self.con = duckdb.connect()
            for t in list(registry.TABLES.values()):
                if t.super_class is None:
                    self._create_physical(t.name)
            for name in list(registry.TABLES):
                self.register_metadata(name)
            if seed:
                seed_mod.load(self)
                self.con.execute("ATTACH ':memory:' AS snap")
                self._snapshot = [r[0] for r in self.con.execute(
                    "SELECT table_name FROM duckdb_tables() WHERE database_name = 'memory'").fetchall()]
                for t in self._snapshot:
                    self.con.execute(f"CREATE TABLE snap.main.{q(t)} AS SELECT * FROM memory.main.{q(t)}")

            self.files = dict(self.seed_files)

    def _create_physical(self, root_name: str) -> None:
        cols = registry.hierarchy_fields(root_name)
        ddl = [f"{q(f.name)} {registry.STORAGE[f.internal_type]}" for f in cols.values()]
        if "sys_class_name" not in cols:
            ddl.append('"sys_class_name" VARCHAR')
        self.con.execute(f"CREATE TABLE {q(registry.physical_table(root_name))} ({', '.join(ddl)})")

    def add_table(self, table: registry.Table) -> None:
        """Register a table defined at runtime (synthetic scale tables)."""
        with self.lock:
            self._create_physical(table.name)
            self.register_metadata(table.name)

    def add_field(self, table: str, f: registry.Field) -> None:
        with self.lock:
            self.con.execute(f"ALTER TABLE {q(registry.physical_table(table))} "
                             f"ADD COLUMN {q(f.name)} {registry.STORAGE[f.internal_type]}")
            registry.TABLES[table].fields.append(f)
            self._added.append((table, f))
            self.insert("sys_dictionary", {
                "name": table, "element": f.name, "column_label": f.label, "internal_type": f.internal_type,
                "max_length": f.max_length, "read_only": False, "mandatory": False, "display": False, "active": True,
            }, user="system")

    def remove_field(self, table: str, name: str) -> None:
        """A platform owner deletes a field: gone from the dictionary and the records."""
        with self.lock:
            self.con.execute(f"ALTER TABLE {q(registry.physical_table(table))} DROP COLUMN {q(name)}")
            registry.TABLES[table].fields[:] = [f for f in registry.TABLES[table].fields if f.name != name]
            self._added = [(t, f) for t, f in self._added if not (t == table and f.name == name)]
            self.con.execute(f"DELETE FROM {q(registry.physical_table('sys_dictionary'))} WHERE name = ? AND element = ?", [table, name])

    def register_metadata(self, name: str) -> None:
        t = registry.TABLES[name]
        self.insert("sys_db_object", {
            "sys_id": stable_id("sys_db_object", name),
            "name": name,
            "label": t.label,
            "super_class": stable_id("sys_db_object", t.super_class) if t.super_class else None,
            "is_extendable": t.extendable,
        }, user="system")
        # the collection row describes the table itself
        self.insert("sys_dictionary", {
            "sys_id": stable_id("sys_dictionary", name, ""),
            "name": name, "element": None, "column_label": t.label,
            "internal_type": "collection", "max_length": 40,
            "read_only": False, "mandatory": False, "display": False, "active": True,
        }, user="system")
        for f in t.fields:  # own fields only, as on an instance
            self.insert("sys_dictionary", {
                "sys_id": stable_id("sys_dictionary", name, f.name),
                "name": name, "element": f.name, "column_label": f.label or f.name,
                "internal_type": f.internal_type, "reference": f.reference,
                "max_length": f.max_length, "read_only": f.read_only,
                "mandatory": f.mandatory, "display": f.display, "active": True,
                "choice": 3 if f.choices else 2 if f.suggestions else 0,
            }, user="system")
            for seq, (value, label) in enumerate(f.choices or tuple((v, v) for v in f.suggestions)):
                self.insert("sys_choice", {
                    "sys_id": stable_id("sys_choice", name, f.name, value),
                    "name": name, "element": f.name, "value": value, "label": label,
                    "sequence": seq * 10, "inactive": False, "language": "en", "dependent_value": "",
                }, user="system")
            for value, label, dependent in f.retired:  # no sequence, as on an instance
                self.insert("sys_choice", {
                    "sys_id": stable_id("sys_choice", name, f.name, value),
                    "name": name, "element": f.name, "value": value, "label": label,
                    "sequence": None, "inactive": True, "language": "en", "dependent_value": dependent,
                }, user="system")
        for element, choices in t.choice_lists.items():
            for seq, (value, label) in enumerate(choices):
                self.insert("sys_choice", {
                    "sys_id": stable_id("sys_choice", name, element, value),
                    "name": name, "element": element, "value": value, "label": label,
                    "sequence": seq + 1, "inactive": False, "language": "en", "dependent_value": "",
                }, user="system")

    @contextlib.contextmanager
    def txn(self):
        """All-or-nothing unit for one API write (used for business-rule aborts)."""
        with self.lock:
            self.con.execute("BEGIN TRANSACTION")
            try:
                yield
            except BaseException:
                self.con.execute("ROLLBACK")
                raise
            self.con.execute("COMMIT")

    def add_synthetic(self, name: str, rows: int, skew: float = 0.0, messy: bool = False, wide: int = 0) -> None:
        with self.lock:
            if name in registry.TABLES:
                self.con.execute(f"DROP TABLE IF EXISTS {q(registry.physical_table(name))}")
            t = registry.define_synthetic(name)
            self._create_physical(t.name)
            self.register_metadata(t.name)
            self.con.execute(f"""
                INSERT INTO {q(registry.physical_table(name))}
                  (sys_id, sys_created_on, sys_created_by, sys_updated_on, sys_updated_by, sys_mod_count,
                   sys_class_name, u_name, u_value, u_amount, u_flag, u_ts)
                SELECT CASE WHEN hash(i, 'skew') % 1000000 < ? * 1000000
                            THEN '0000' || substr(md5(? || i::VARCHAR), 5) ELSE md5(? || i::VARCHAR) END,
                       TIMESTAMP '2025-01-01' + to_seconds(i), 'system',
                       TIMESTAMP '2025-01-01' + to_seconds(i), 'system', 0, ?,
                       'row ' || i, (i % 1000)::INTEGER, (i % 997) * 1.5, i % 2 = 0,
                       TIMESTAMP '2025-01-01' + to_seconds(i * 7)
                FROM range(?) t(i)""", [skew, name, name, name, rows])
            if wide:  # long texts
                self.con.execute(f"UPDATE {q(registry.physical_table(name))} SET u_name = rpad(u_name, ?, 'x')", [wide])
            if messy:  # empty values, mixed case, characters with a meaning in encoded queries, few distinct values
                self.con.execute(f"""
                    UPDATE {q(registry.physical_table(name))} SET
                      u_name = CASE hash(sys_id, 1) % 12 WHEN 0 THEN NULL WHEN 1 THEN '' WHEN 2 THEN 'Alpha' WHEN 3 THEN 'ALPHA'
                        WHEN 4 THEN 'alpha,beta' WHEN 5 THEN 'a^b' WHEN 6 THEN 'x@y' WHEN 7 THEN 'NULL' WHEN 8 THEN 'Ärger'
                        WHEN 9 THEN 'ärger' WHEN 10 THEN 'javascript:1' ELSE 'beta' END,
                      u_value = CASE hash(sys_id, 2) % 5 WHEN 0 THEN NULL ELSE (hash(sys_id, 3) % 21)::INTEGER - 10 END,
                      u_amount = CASE hash(sys_id, 4) % 6 WHEN 0 THEN NULL ELSE ((hash(sys_id, 5) % 9)::INTEGER - 4) * 0.25 END,
                      u_flag = CASE hash(sys_id, 6) % 4 WHEN 0 THEN NULL WHEN 1 THEN false ELSE true END,
                      u_ts = CASE hash(sys_id, 7) % 6 WHEN 0 THEN NULL
                        ELSE TIMESTAMP '2026-03-28 22:00:00' + to_minutes((hash(sys_id, 8) % 10)::INTEGER * 60) END""")

    # ---------------------------------------------------------------- writes
    def insert(self, table: str, values: dict[str, Any], user: str = "admin") -> str:
        fmap = registry.field_map(table)
        row = {k: v for k, v in values.items() if k in fmap}
        ts = row.get("sys_created_on") or now()
        row.setdefault("sys_id", new_id())
        row.setdefault("sys_created_on", ts)
        row.setdefault("sys_updated_on", ts)
        row.setdefault("sys_created_by", user)
        row.setdefault("sys_updated_by", user)
        row.setdefault("sys_mod_count", 0)
        row["sys_class_name"] = table
        cols = list(row)
        with self.lock:
            self.con.execute(
                f"INSERT INTO {q(registry.physical_table(table))} ({', '.join(map(q, cols))}) "
                f"VALUES ({', '.join('?' for _ in cols)})",
                [row[c] for c in cols],
            )
        return row["sys_id"]

    def update(self, table: str, sys_id: str, values: dict[str, Any], user: str = "admin") -> None:
        before = self.get(table, sys_id) if table not in ("sys_audit",) else None
        self._update(table, sys_id, values, user)
        if before is not None:
            after = self.get(table, sys_id) or {}
            for name in values:
                if name.startswith("sys_") or audit_text(before.get(name)) == audit_text(after.get(name)):
                    continue
                self.audit(before["sys_class_name"], sys_id, name, audit_text(before.get(name)),
                           audit_text(after.get(name)), after.get("sys_mod_count", 0), user)

    def audit(self, table: str, sys_id: str, field: str, old: Any, new: Any, checkpoint: int, user: str) -> None:
        self.insert("sys_audit", {"tablename": table, "fieldname": field, "documentkey": sys_id, "oldvalue": old,
                                  "newvalue": new, "user": user, "record_checkpoint": checkpoint,
                                  "internal_checkpoint": f"{checkpoint:018x}"}, user=user)

    def _update(self, table: str, sys_id: str, values: dict[str, Any], user: str = "admin") -> None:
        values = dict(values)
        values["sys_updated_on"] = now()
        values["sys_updated_by"] = user
        sets = ", ".join(f"{q(c)} = ?" for c in values)
        with self.lock:
            self.con.execute(
                f"UPDATE {q(registry.physical_table(table))} SET {sets}, sys_mod_count = sys_mod_count + 1 "
                f"WHERE sys_id = ?",
                [*values.values(), sys_id],
            )

    def delete(self, table: str, sys_id: str) -> None:
        with self.lock:
            self.con.execute(f"DELETE FROM {q(registry.physical_table(table))} WHERE sys_id = ?", [sys_id])

    def next_number(self, table: str) -> str | None:
        prefix = None
        for cls in reversed(registry.ancestors(table)):
            prefix = registry.TABLES[cls].number_prefix
            if prefix:
                break
        if prefix is None or "number" not in registry.field_map(table):
            return None
        with self.lock:
            cur = self.con.execute(
                f"SELECT max(TRY_CAST(substr(number, ?) AS BIGINT)) FROM {q(registry.physical_table(table))} "
                f"WHERE starts_with(number, ?)", [len(prefix) + 1, prefix]).fetchone()[0]
        return f"{prefix}{(cur or 10000) + 1:07d}"

    # ---------------------------------------------------------------- reads
    def class_filter(self, table: str) -> tuple[str, list[Any]]:
        classes = registry.descendants(table)
        return f"sys_class_name IN ({', '.join('?' for _ in classes)})", classes

    def select(self, table: str, where: str = "TRUE", params: Iterable[Any] = (),
               order: str = "sys_id", limit: int | None = None, offset: int = 0) -> list[dict[str, Any]]:
        cf, cp = self.class_filter(table)
        sql = f"SELECT * FROM {q(registry.physical_table(table))} WHERE {cf} AND ({where}) ORDER BY {order}"
        args = [*cp, *params]
        if limit is not None:
            sql += " LIMIT ? OFFSET ?"
            args += [limit, offset]
        with self.lock:
            cur = self.con.execute(sql, args)
            names = [d[0] for d in cur.description]
            return [dict(zip(names, r)) for r in cur.fetchall()]

    def count(self, table: str, where: str = "TRUE", params: Iterable[Any] = ()) -> int:
        cf, cp = self.class_filter(table)
        with self.lock:
            return self.con.execute(
                f"SELECT count(*) FROM {q(registry.physical_table(table))} WHERE {cf} AND ({where})",
                [*cp, *params],
            ).fetchone()[0]

    def get(self, table: str, sys_id: str) -> dict[str, Any] | None:
        rows = self.select(table, "sys_id = ?", [sys_id], limit=1)
        return rows[0] if rows else None

    def displays(self, table: str, ids: set[str]) -> dict[str, str]:
        """sys_id -> display value for a referenced table, in one query."""
        ids = {i for i in ids if i}
        if not ids or registry.get(table) is None:
            return {}
        dfield = registry.display_field(table)
        with self.lock:
            rows = self.con.execute(
                f"SELECT sys_id, {q(dfield)} FROM {q(registry.physical_table(table))} "
                f"WHERE sys_id IN ({', '.join('?' for _ in ids)})",
                list(ids),
            ).fetchall()
        return {r[0]: "" if r[1] is None else str(r[1]) for r in rows}
