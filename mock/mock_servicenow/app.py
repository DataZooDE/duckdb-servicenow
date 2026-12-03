"""Flask app: Table API plus /__mock control endpoints."""

from __future__ import annotations

import time
from typing import Any
from urllib.parse import urlencode

from flask import Flask, Response, g, jsonify, request

from . import registry, writes
from .auth import AuthConfig
from .query import QueryError, compile_query
from .serialize import Renderer
from .store import Store

MAX_LIMIT = 10000


def envelope(status: int, message: str, detail: str | None = None) -> Response:
    resp = jsonify({"error": {"message": message, "detail": detail}, "status": "failure"})
    resp.status_code = status
    return resp


def _truthy(v: str | None) -> bool:
    return (v or "").lower() == "true"


def create_app() -> Flask:
    app = Flask(__name__)
    app.json.sort_keys = False
    store = Store()
    auth = AuthConfig()
    log: list[dict[str, Any]] = []
    app.config.update(store=store, auth=auth, log=log)

    # ------------------------------------------------------------ plumbing
    @app.before_request
    def _before() -> Response | None:
        if request.path.startswith("/__mock"):
            return None
        log.append({
            "ts": time.time(), "method": request.method, "path": request.path,
            "args": {k: request.args.getlist(k) if len(request.args.getlist(k)) > 1 else request.args[k]
                     for k in request.args},
            "headers": {k: v for k, v in request.headers.items()
                        if k.lower() in ("user-agent", "x-useragent", "content-type", "accept")},
            "body": request.get_data(as_text=True) or None,
        })
        g.user = auth.check(request.headers.get("Authorization"))
        if request.path.startswith("/api/") and g.user is None:
            resp = envelope(401, "User Not Authenticated", "Required to provide Auth information")
            resp.headers["WWW-Authenticate"] = 'Basic realm="Service-now"'
            return resp
        return None

    def strict() -> bool:
        return request.headers.get("X-Mock-Strict", "true").lower() != "false"

    def renderer(table: str) -> Renderer:
        fields = request.args.get("sysparm_fields")
        return Renderer(
            store, table, request.host_url,
            display=request.args.get("sysparm_display_value", "false"),
            exclude_link=_truthy(request.args.get("sysparm_exclude_reference_link")),
            fields=[f.strip() for f in fields.split(",") if f.strip()] if fields else None,
        )

    def link_header(table: str, limit: int, offset: int, total: int) -> str:
        def url(off: int) -> str:
            args = {k: v for k, v in request.args.items() if k not in ("sysparm_offset", "sysparm_limit")}
            args |= {"sysparm_limit": limit, "sysparm_offset": off}
            return f"<{request.base_url}?{urlencode(args)}>"
        parts = [f'{url(0)};rel="first"']
        if offset > 0:
            parts.append(f'{url(max(0, offset - limit))};rel="prev"')
        if offset + limit < total:
            parts.append(f'{url(offset + limit)};rel="next"')
        last = max(0, ((total - 1) // limit) * limit) if total else 0
        parts.append(f'{url(last)};rel="last"')
        return ",".join(parts)

    # ------------------------------------------------------------ table api
    @app.get("/api/now/table/<table>")
    @app.get("/api/now/v2/table/<table>")
    def table_list(table: str) -> Response:
        if registry.get(table) is None:
            return envelope(400, f"Invalid table {table}")
        try:
            cq = compile_query(table, request.args.get("sysparm_query"))
        except QueryError as e:
            if strict():
                return envelope(400, "Invalid query", str(e))
            cq = compile_query(table, None)
        try:
            limit = min(int(request.args.get("sysparm_limit", MAX_LIMIT)), MAX_LIMIT)
            offset = int(request.args.get("sysparm_offset", 0))
        except ValueError:
            return envelope(400, "Invalid sysparm_limit or sysparm_offset")
        rows = store.select(table, cq.where, cq.params, cq.order_sql(), limit, offset)
        resp = jsonify({"result": renderer(table).render(rows)})
        need_total = not _truthy(request.args.get("sysparm_no_count"))
        total = store.count(table, cq.where, cq.params) if need_total else None
        if total is not None:
            resp.headers["X-Total-Count"] = str(total)
        if not _truthy(request.args.get("sysparm_suppress_pagination_header")):
            known = total if total is not None else offset + len(rows) + (1 if len(rows) == limit else 0)
            resp.headers["Link"] = link_header(table, max(limit, 1), offset, known)
        return resp

    @app.get("/api/now/table/<table>/<sys_id>")
    @app.get("/api/now/v2/table/<table>/<sys_id>")
    def table_get(table: str, sys_id: str) -> Response:
        if registry.get(table) is None:
            return envelope(400, f"Invalid table {table}")
        row = store.get(table, sys_id)
        if row is None:
            return envelope(404, "No Record found", "Record doesn't exist or ACL restricts the record retrieval")
        return jsonify({"result": renderer(table).render([row])[0]})

    def body() -> dict[str, Any] | Response:
        data = request.get_json(silent=True)
        if not isinstance(data, dict):
            return envelope(400, "Exception while reading request", "Request body is not a JSON object")
        return data

    def input_display() -> bool:
        return _truthy(request.args.get("sysparm_input_display_value"))

    @app.post("/api/now/table/<table>")
    @app.post("/api/now/v2/table/<table>")
    def table_insert(table: str) -> Response:
        if registry.get(table) is None:
            return envelope(400, f"Invalid table {table}")
        data = body()
        if isinstance(data, Response):
            return data
        try:
            values, journals = writes.prepare(store, table, data, inserting=True, input_display=input_display())
        except QueryError as e:
            if strict():
                return envelope(400, "Invalid value", str(e))
            values, journals = {}, {}
        with store.lock:
            if "sys_id" in values and store.get(registry.root(table), values["sys_id"]) is not None:
                return envelope(403, "Operation Failed", "Error during insert of {} (duplicate sys_id)".format(table))
            number = store.next_number(table)
            if number and "number" in registry.field_map(table):
                values["number"] = number
            sys_id = store.insert(table, values, user=g.user)
            writes.write_journals(store, table, sys_id, journals, g.user)
        resp = jsonify({"result": renderer(table).render([store.get(table, sys_id)])[0]})
        resp.status_code = 201
        resp.headers["Location"] = f"{request.host_url.rstrip('/')}/api/now/table/{table}/{sys_id}"
        return resp

    @app.route("/api/now/table/<table>/<sys_id>", methods=["PATCH", "PUT"])
    @app.route("/api/now/v2/table/<table>/<sys_id>", methods=["PATCH", "PUT"])
    def table_update(table: str, sys_id: str) -> Response:
        if registry.get(table) is None:
            return envelope(400, f"Invalid table {table}")
        data = body()
        if isinstance(data, Response):
            return data
        row = store.get(table, sys_id)
        if row is None:
            return envelope(404, "No Record found", "Record doesn't exist or ACL restricts the record retrieval")
        cls = row["sys_class_name"]
        try:
            values, journals = writes.prepare(store, cls, data, inserting=False, input_display=input_display())
        except QueryError as e:
            if strict():
                return envelope(400, "Invalid value", str(e))
            values, journals = {}, {}
        with store.lock:
            if values or journals:
                store.update(cls, sys_id, values, user=g.user)
            writes.write_journals(store, cls, sys_id, journals, g.user)
        return jsonify({"result": renderer(table).render([store.get(table, sys_id)])[0]})

    @app.delete("/api/now/table/<table>/<sys_id>")
    @app.delete("/api/now/v2/table/<table>/<sys_id>")
    def table_delete(table: str, sys_id: str) -> Response:
        if registry.get(table) is None:
            return envelope(400, f"Invalid table {table}")
        with store.lock:
            row = store.get(table, sys_id)
            if row is None:
                return envelope(404, "No Record found", "Record doesn't exist or ACL restricts the record retrieval")
            store.delete(table, sys_id)
            store.insert("sys_audit_delete", {"tablename": row["sys_class_name"], "documentkey": sys_id}, user=g.user)
        return Response(status=204)

    # ------------------------------------------------------------ control
    @app.post("/__mock/reset")
    def mock_reset() -> Response:
        store.reset()
        log.clear()
        auth.tokens.clear()
        return jsonify({"ok": True})

    @app.get("/__mock/requests")
    def mock_requests() -> Response:
        return jsonify(log)

    @app.delete("/__mock/requests")
    def mock_requests_clear() -> Response:
        log.clear()
        return jsonify({"ok": True})

    return app
