"""Flask app: Table, Aggregate, Batch and OAuth APIs plus /__mock control endpoints."""

from __future__ import annotations

import json

import base64
import re
import secrets
import threading
import time
from dataclasses import dataclass, field
from typing import Any
from urllib.parse import urlencode

from flask import Flask, Response, g, jsonify, request

from . import registry, stats, writes
from .auth import AuthConfig
from .query import QueryError, compile_query
from .serialize import Renderer
from .store import Store

NOT_FOUND = "Record doesn't exist or ACL restricts the record retrieval"


class Abort(Exception):
    def __init__(self, response: Response) -> None:
        self.response = response


def envelope(status: int, message: str, detail: str | None = None) -> Response:
    resp = jsonify({"error": {"message": message, "detail": detail}, "status": "failure"})
    resp.status_code = status
    return resp


def _truthy(v: str | None) -> bool:
    return (v or "").lower() == "true"


@dataclass
class Control:
    """Everything a test can configure; cleared by /__mock/reset."""
    max_limit: int = 10000
    no_link: int = 0  # 1: a gateway drops the Link header
    fixed_ms: float = 0  # per request, and per rendered cell: the shape measured on a PDI is 180 ms and 0.03 ms
    cell_ms: float = 0
    max_url: int = 8192  # bytes of path and query; longer requests get a 414
    token_ttl: int = 1800
    clients: dict[str, str] = field(default_factory=lambda: {"mock-client": "mock-secret"})
    client_users: dict[str, str] = field(default_factory=lambda: {"mock-client": "admin"})
    refresh: dict[str, tuple[str, str]] = field(default_factory=dict)  # token -> (client, user)
    # authorization code (RFC 6749 + PKCE): public clients need no secret; each client has exactly one redirect URI
    public_clients: set[str] = field(default_factory=lambda: {"mock-public"})
    redirects: dict[str, str] = field(default_factory=lambda: {"mock-public": "http://localhost:65000/",
                                                               "mock-client": "http://localhost:65000/"})
    codes: dict[str, dict[str, str]] = field(default_factory=dict)
    login_as: str = "admin"  # the user who "consents" in the mock's browser step
    deny_consent: bool = False
    rotate_refresh: bool = True  # a refresh returns a new refresh token, and the old one is dead
    # JWT bearer: client -> {"public_pem", "kid" (optional), "secret": bool}
    jwt_clients: dict[str, dict[str, Any]] = field(default_factory=dict)
    jti_seen: set[str] = field(default_factory=set)
    rules: list[dict[str, Any]] = field(default_factory=list)
    acls: list[dict[str, Any]] = field(default_factory=list)
    attachment_redirect: bool = False
    row_acls: list[dict[str, Any]] = field(default_factory=list)  # {table, hide: encoded query}
    field_acls: list[dict[str, Any]] = field(default_factory=list)  # {table, field, walk}: hidden, and not allowed in a query
    faults: list[dict[str, Any]] = field(default_factory=list)
    log: list[dict[str, Any]] = field(default_factory=list)


def create_app() -> Flask:
    app = Flask(__name__)
    app.json.sort_keys = False
    store = Store()
    auth = AuthConfig()
    ctl = Control()
    app.config.update(store=store, auth=auth, control=ctl)

    # ------------------------------------------------------------ plumbing
    fault_lock = threading.Lock()
    active: dict[str, int] = {}

    def _fault() -> dict[str, Any] | None:
        """The first matching fault; delay-only faults add their delay and do not shadow the others."""
        hit, delay = None, 0
        with fault_lock:
            for f in ctl.faults:
                only_delay = "delay_ms" in f and not set(f) & {"status", "drop", "corrupt", "ignore_query", "ignore_upper", "ignore_order", "then_sql", "body", "text", "close_after", "close_before"}
                if f.get("times", 1) <= 0 or (hit and not only_delay):
                    continue
                if not request.path.startswith(f.get("path", "/")):
                    continue
                if f.get("method") and f["method"].upper() != request.method:
                    continue
                if int(request.args.get("sysparm_limit", 0)) < f.get("min_limit", 0):  # only pages this large fail
                    continue
                if f.get("skip", 0) > 0:  # let the first requests through
                    f["skip"] -= 1
                    continue
                f["times"] = f.get("times", 1) - 1
                delay += f.get("delay_ms", 0)
                if not only_delay:
                    hit = dict(f)
        if delay:
            time.sleep(delay / 1000)
        return hit

    def _broken() -> Response:
        # headers promise a body that never arrives, then the connection closes
        def stream():
            yield b'{"result": '
            raise ConnectionAbortedError("mock fault: connection dropped")
        resp = Response(stream(), status=200, mimetype="application/json")
        resp.headers["Content-Length"] = "4096"
        resp.headers["Connection"] = "close"
        return resp

    @app.before_request
    def _before() -> Response | None:
        g.drop = False
        g.corrupt = None
        g.ignore_query = False
        g.ignore_upper = False
        g.ignore_order = False
        g.then_sql = None
        g.close_after = False
        if request.path.startswith("/__mock"):
            return None
        entry = {
            "ts": time.time(), "method": request.method, "path": request.path,
            "args": {k: (request.args.getlist(k) if len(request.args.getlist(k)) > 1 else request.args[k])
                     for k in request.args},
            "headers": {k: v for k, v in request.headers.items()
                        if k.lower() in ("user-agent", "x-useragent", "content-type", "accept", "x-mock-batch")},
            "body": request.get_data(as_text=True) or None,
            "conn": f"{request.remote_addr}:{request.environ.get('REMOTE_PORT')}",
            "cookie": request.headers.get("Cookie"),
        }
        with fault_lock:
            active[request.path] = active.get(request.path, 0) + 1
            entry["active"] = active[request.path]  # requests for this path at this moment, this one included
        ctl.log.append(entry)
        g.entry = entry
        if len(request.full_path.encode()) > ctl.max_url or len(request.query_string) > ctl.max_url:
            return envelope(414, "Request-URI Too Long")
        f = _fault()
        if f:
            if "body" in f:  # a 2xx whose body is not the expected one
                return Response(json.dumps(f["body"]), status=f.get("status", 200), mimetype="application/json")
            if "text" in f:  # a page of a proxy or of a hibernating instance
                return Response(f["text"].encode(f.get("encoding", "utf-8")), status=f.get("status", 200), mimetype="text/html")
            if f.get("close_before"):
                request.environ["werkzeug.socket"].shutdown(2)
                return Response(status=204)
            if f.get("close_after"):
                g.close_after = True
            elif f.get("ignore_query"):  # what a non-strict instance does with a condition it does not know
                g.ignore_query = True
            elif f.get("ignore_upper"):  # ... or only the upper bound of a key range
                g.ignore_upper = True
            elif f.get("ignore_order"):  # sorts by something else
                g.ignore_order = True
            elif f.get("then_sql"):  # records change right after this answer
                g.then_sql = f["then_sql"]
            elif f.get("corrupt"):
                g.corrupt = dict(f["corrupt"])
            elif f.get("drop"):
                if not f.get("apply"):
                    return _broken()
                g.drop = True
            elif f.get("status"):
                resp = envelope(f["status"], f.get("message", "Mock fault"), f.get("detail"))
                for k, v in (f.get("headers") or {}).items():
                    resp.headers[k] = v
                return resp
        if request.path == "/oauth_token.do":
            return None
        g.user = auth.check(request.headers.get("Authorization"))
        entry["user"] = g.user
        if request.path.startswith("/api/") and g.user is None:
            resp = envelope(401, "User is not authenticated", "Required to provide Auth information")
            resp.headers["WWW-Authenticate"] = 'Basic realm="Service-now"'
            return resp
        return None

    @app.after_request
    def _after(resp: Response) -> Response:
        entry = getattr(g, "entry", None)
        if entry is not None:
            entry["status"] = resp.status_code
            with fault_lock:
                active[request.path] -= 1
            resp.headers["Set-Cookie"] = f"JSESSIONID={secrets.token_hex(8)}; Path=/; HttpOnly"
            if getattr(g, "close_after", False):  # an idle timeout: the connection just goes away
                sock = request.environ.get("werkzeug.socket")
                resp.call_on_close(lambda: sock.shutdown(2))
        if getattr(g, "then_sql", None):
            with store.lock:
                store.con.execute(g.then_sql)
        if getattr(g, "corrupt", None) and resp.is_json:
            body = resp.get_json()
            rows = body.get("result") if isinstance(body, dict) else None
            for row in rows if isinstance(rows, list) else [rows] if isinstance(rows, dict) else []:
                for k, v in g.corrupt.items():
                    if k in row:
                        if isinstance(row[k], dict):
                            row[k]["value"] = v
                        else:
                            row[k] = v
            resp.set_data(json.dumps(body))
        if getattr(g, "drop", False):
            return _broken()
        return resp

    @app.errorhandler(Abort)
    def _abort(e: Abort) -> Response:
        return e.response

    def strict() -> bool:
        return request.headers.get("X-Mock-Strict", "true").lower() != "false"

    def check_table(table: str) -> None:
        if registry.get(table) is None:
            raise Abort(envelope(400, f"Invalid table {table}"))

    def check_acl(table: str, op: str) -> None:
        for a in ctl.acls:
            if a["table"] in registry.ancestors(table) and op in a.get("operations", []):
                raise Abort(envelope(403, "User Not Authorized", f"ACL denies {op} on {table}"))

    def check_rules(table: str, op: str, sys_id: str) -> None:
        for r in ctl.rules:
            if r["table"] not in registry.ancestors(table) or op not in r.get("operations", []):
                continue
            cq = compile_query(table, r.get("condition"))
            if store.count(table, f"sys_id = ? AND ({cq.where})", [sys_id, *cq.params]):
                if "set" in r:  # a rule that computes a value, as incident's priority lookup
                    store.update(table, sys_id, dict(r["set"]), user=g.user)
                    continue
                raise Abort(envelope(403, "Operation Failed", r.get("message", "Rejected by business rule")))

    def check_query_rights(table: str, query: str | None) -> None:
        """A condition on a field the user may not read is refused as a whole, as on a PDI (also on the field after a dot-walk if
        the ACL says so: a PDI allows most)."""
        for a in ctl.field_acls:
            for term in re.split(r"\^(?:NQ|OR(?!DERBY))?", query or ""):
                path = re.match(r"(?:ORDERBYDESC|ORDERBY)?([a-z0-9_.]*)", term).group(1)
                *hops, leaf = path.split(".")
                direct = not hops and a["table"] in registry.ancestors(table)
                if leaf == a["field"] and (direct or (hops and a.get("walk"))):
                    raise Abort(envelope(403, "Insufficient rights to query records",
                                         "Field(s) present in the query do not have permission to be read"))

    def without_hidden_fields(table: str, rows: list[dict[str, Any]]) -> list[dict[str, Any]]:
        hidden = {a["field"] for a in ctl.field_acls if a["table"] in registry.ancestors(table)}
        return [{k: v for k, v in r.items() if k not in hidden} for r in rows] if hidden else rows

    def visible(table: str, rows: list[dict[str, Any]]) -> list[dict[str, Any]]:
        """Row-level read ACLs act after the limit: a page can come back short, or empty, mid-table."""
        for a in ctl.row_acls:
            if rows and a["table"] in registry.ancestors(table):
                cq = compile_query(table, a["hide"])
                ids = [r["sys_id"] for r in rows]
                hidden = {r["sys_id"] for r in store.select(
                    table, f"sys_id IN ({', '.join('?' for _ in ids)}) AND ({cq.where})", [*ids, *cq.params])}
                rows = [r for r in rows if r["sys_id"] not in hidden]
        return rows

    def renderer(table: str) -> Renderer:
        fields = request.args.get("sysparm_fields")
        return Renderer(
            store, table, request.host_url,
            display=request.args.get("sysparm_display_value", "false"),
            exclude_link=_truthy(request.args.get("sysparm_exclude_reference_link")),
            fields=[f.strip() for f in fields.split(",") if f.strip()] if fields else None,
            visible=visible,
        )

    def link_header(limit: int, offset: int, total: int) -> str:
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

    def body() -> dict[str, Any]:
        data = request.get_json(silent=True)
        if not isinstance(data, dict):
            raise Abort(envelope(400, "Exception while reading request", "Request body is not a JSON object"))
        return data

    def prepare(table: str, inserting: bool) -> tuple[dict[str, Any], dict[str, str]]:
        try:
            return writes.prepare(store, table, body(), inserting=inserting,
                                  input_display=_truthy(request.args.get("sysparm_input_display_value")))
        except QueryError as e:
            if strict():
                raise Abort(envelope(400, "Invalid value", str(e))) from None
            return {}, {}

    # ------------------------------------------------------------ table api
    @app.get("/api/now/table/<table>")
    @app.get("/api/now/v2/table/<table>")
    def table_list(table: str) -> Response:
        check_table(table)
        check_acl(table, "read")
        check_query_rights(table, request.args.get("sysparm_query"))
        try:
            query = None if g.ignore_query else request.args.get("sysparm_query")
            if g.ignore_upper and query:
                query = "^".join(t for t in query.split("^") if not t.startswith("sys_id<"))
            if g.ignore_order and query:
                query = "^".join(t for t in query.split("^") if not t.startswith("ORDERBY"))
            if query and "javascript:gs.getUser" in query:  # the two an instance evaluates for the logged-in user
                with store.lock:
                    me = store.con.execute("SELECT sys_id FROM t_sys_user WHERE user_name = ?", [g.user]).fetchone()
                query = query.replace("javascript:gs.getUserID()", me[0] if me else "none")
                query = query.replace("javascript:gs.getUserName()", g.user or "")
            cq = compile_query(table, query, strict())
        except QueryError as e:
            return envelope(400, "Invalid query", str(e))
        try:
            limit = min(int(request.args.get("sysparm_limit", ctl.max_limit)), ctl.max_limit)
            offset = int(request.args.get("sysparm_offset", 0))
        except ValueError:
            return envelope(400, "Invalid sysparm_limit or sysparm_offset")
        rows = store.select(table, cq.where, cq.params, cq.order_sql(), limit, offset)
        shown = without_hidden_fields(table, renderer(table).render(visible(table, rows)))
        if ctl.fixed_ms or ctl.cell_ms:
            time.sleep((ctl.fixed_ms + ctl.cell_ms * sum(len(r) for r in shown)) / 1000)
        resp = jsonify({"result": shown})
        # Observed on a PDI: without a count there is no Link header, and X-Total-Count is the number of rows
        # this page had before ACLs hid some.
        if _truthy(request.args.get("sysparm_no_count")):
            resp.headers["X-Total-Count"] = str(len(rows))
            return resp
        total = store.count(table, cq.where, cq.params)
        resp.headers["X-Total-Count"] = str(total)
        if not _truthy(request.args.get("sysparm_suppress_pagination_header")) and total > limit and not ctl.no_link:
            link = link_header(max(limit, 1), offset, total)
            # Observed on a PDI: a Link header of 6,994 bytes passed, one of about 7,200 did not; the answer is this 400.
            if len(link) > 7000:
                return envelope(400, "Pagination not supported",
                                "The requested query is too long to build the response pagination header URLs.")
            resp.headers["Link"] = link
        return resp

    @app.get("/api/now/table/<table>/<sys_id>")
    @app.get("/api/now/v2/table/<table>/<sys_id>")
    def table_get(table: str, sys_id: str) -> Response:
        check_table(table)
        check_acl(table, "read")
        row = store.get(table, sys_id)
        if row is None:
            return envelope(404, "No Record found", NOT_FOUND)
        return jsonify({"result": renderer(table).render([row])[0]})

    @app.post("/api/now/table/<table>")
    @app.post("/api/now/v2/table/<table>")
    def table_insert(table: str) -> Response:
        check_table(table)
        check_acl(table, "create")
        values, journals = prepare(table, inserting=True)
        with store.txn():
            if "sys_id" in values and store.get(registry.root(table), values["sys_id"]) is not None:
                raise Abort(envelope(403, "Operation Failed", f"Error during insert of {table} (duplicate sys_id)"))
            number = store.next_number(table)
            if number:
                values["number"] = number
            sys_id = store.insert(table, values, user=g.user)
            writes.write_journals(store, table, sys_id, journals, g.user)
            check_rules(table, "insert", sys_id)
        resp = jsonify({"result": renderer(table).render([store.get(table, sys_id)])[0]})
        resp.status_code = 201
        resp.headers["Location"] = f"{request.host_url.rstrip('/')}/api/now/table/{table}/{sys_id}"
        return resp

    @app.route("/api/now/table/<table>/<sys_id>", methods=["PATCH", "PUT"])
    @app.route("/api/now/v2/table/<table>/<sys_id>", methods=["PATCH", "PUT"])
    def table_update(table: str, sys_id: str) -> Response:
        check_table(table)
        check_acl(table, "write")
        row = store.get(table, sys_id)
        if row is None:
            return envelope(404, "No Record found", NOT_FOUND)
        cls = row["sys_class_name"]
        values, journals = prepare(cls, inserting=False)
        with store.txn():
            if values or journals:
                store.update(cls, sys_id, values, user=g.user)
            writes.write_journals(store, cls, sys_id, journals, g.user)
            check_rules(cls, "update", sys_id)
        return jsonify({"result": renderer(table).render([store.get(table, sys_id)])[0]})

    @app.delete("/api/now/table/<table>/<sys_id>")
    @app.delete("/api/now/v2/table/<table>/<sys_id>")
    def table_delete(table: str, sys_id: str) -> Response:
        check_table(table)
        check_acl(table, "delete")
        with store.txn():
            row = store.get(table, sys_id)
            if row is None:
                raise Abort(envelope(404, "No Record found", NOT_FOUND))
            check_rules(row["sys_class_name"], "delete", sys_id)
            store.delete(table, sys_id)
            store.insert("sys_audit_delete", {"tablename": row["sys_class_name"], "documentkey": sys_id}, user=g.user)
            store.audit(row["sys_class_name"], sys_id, "DELETED", "DELETED", "DELETED", -1, g.user)
        return Response(status=204)

    # ------------------------------------------------------------ attachment api
    def attachment_meta(sys_id: str) -> dict[str, Any] | None:
        """The attachment, if the user may read the record it belongs to (the instance answers 404 otherwise)."""
        rows = store.select("sys_attachment", "sys_id = ?", [sys_id], limit=1)
        if not rows:
            return None
        att = rows[0]
        parent = att["table_name"]
        if registry.get(parent) is None:
            return None
        for acl in ctl.acls:
            if acl["table"] in registry.ancestors(parent) and "read" in acl.get("operations", []):
                return None
        rec = store.get(parent, att["table_sys_id"])
        if rec is None or not visible(parent, [rec]):
            return None
        return att

    def attachment_json(att: dict[str, Any]) -> dict[str, Any]:
        base = request.host_url.rstrip("/")
        return {"sys_id": att["sys_id"], "file_name": att["file_name"], "content_type": att["content_type"],
                "size_bytes": str(att["size_bytes"]), "table_name": att["table_name"], "table_sys_id": att["table_sys_id"],
                "download_link": f"{base}/api/now/attachment/{att['sys_id']}/file"}

    @app.get("/api/now/attachment/<sys_id>")
    @app.get("/api/now/v1/attachment/<sys_id>")
    def attachment_get(sys_id: str) -> Response:
        att = attachment_meta(sys_id)
        if att is None:
            return envelope(404, "Record doesn't exist or ACL restricts the record retrieval")
        return jsonify({"result": attachment_json(att)})

    @app.get("/api/now/attachment/<sys_id>/file")
    @app.get("/api/now/v1/attachment/<sys_id>/file")
    def attachment_file(sys_id: str) -> Response:
        att = attachment_meta(sys_id)
        if att is None:
            return envelope(404, "Record doesn't exist or ACL restricts the record retrieval")
        if ctl.attachment_redirect:
            return Response(status=302, headers={"Location": "https://files.example.com/blob/" + sys_id})
        return Response(store.files.get(sys_id, b""), status=200, mimetype=att["content_type"])

    @app.post("/api/now/attachment/file")
    @app.post("/api/now/v1/attachment/file")
    def attachment_upload() -> Response:
        table = request.args.get("table_name", "")
        parent = request.args.get("table_sys_id", "")
        name = request.args.get("file_name", "")
        check_table(table)
        check_acl(table, "write")
        if not name or store.get(table, parent) is None:
            return envelope(400, "Failed to create the attachment. File part might be missing in the request.")
        data = request.get_data()
        ctype = request.content_type or "application/octet-stream"
        sys_id = store.insert("sys_attachment", {"file_name": name, "content_type": ctype, "size_bytes": len(data),
                                                 "table_name": table, "table_sys_id": parent}, user=g.user)
        store.files[sys_id] = data
        resp = jsonify({"result": attachment_json(store.get("sys_attachment", sys_id))})
        resp.status_code = 201
        return resp

    @app.delete("/api/now/attachment/<sys_id>")
    @app.delete("/api/now/v1/attachment/<sys_id>")
    def attachment_delete(sys_id: str) -> Response:
        att = attachment_meta(sys_id)
        if att is None:
            return envelope(404, "Record doesn't exist or ACL restricts the record retrieval")
        store.delete("sys_attachment", sys_id)
        store.files.pop(sys_id, None)
        return Response(status=204)

    @app.post("/__mock/attachment")
    def mock_attachment() -> Response:
        """A file attached to a record, bytes in base64: {table_name, table_sys_id, file_name, content_type, content_b64}."""
        spec = request.get_json() or {}
        data = base64.b64decode(spec.get("content_b64", ""))
        sys_id = store.insert("sys_attachment", {"file_name": spec["file_name"], "content_type": spec.get("content_type", "application/octet-stream"),
                                                 "size_bytes": spec.get("size_bytes", len(data)), "table_name": spec["table_name"],
                                                 "table_sys_id": spec["table_sys_id"]}, user="admin")
        store.files[sys_id] = data
        return jsonify({"sys_id": sys_id})

    @app.post("/__mock/attachment_redirect")
    def mock_attachment_redirect() -> Response:
        ctl.attachment_redirect = bool((request.get_json() or {}).get("on"))
        return jsonify({"ok": True})

    # ------------------------------------------------------------ aggregate api
    @app.get("/api/now/stats/<table>")
    @app.get("/api/now/v1/stats/<table>")
    def stats_api(table: str) -> Response:
        check_table(table)
        check_acl(table, "read")
        for a in ctl.acls:
            if a["table"] in registry.ancestors(table) and "aggregate" in a.get("operations", []):
                return envelope(403, "Insufficient rights to query records", f"No permission to read and aggregate table '{table}'")
        check_query_rights(table, request.args.get("sysparm_query"))
        try:
            return jsonify({"result": stats.run(store, table, request.args, strict())})
        except stats.StatsError as e:
            return envelope(e.status, e.message, e.detail)
        except QueryError as e:
            return envelope(400, "Invalid query", str(e))

    # ------------------------------------------------------------ import set api
    import_sets = {"n": 10000}

    def _transform(target: str, tmap: dict, row: dict[str, Any]) -> dict[str, Any]:
        """One transform map over one staging row: inserted / updated / error, as an instance reports it."""
        values: dict[str, Any] = {}
        for src, dst in tmap["fields"].items():
            raw = row.get(src)
            if raw in (None, ""):
                continue
            f = registry.field_map(target).get(dst)
            if dst in tmap["display"]:
                try:
                    values[dst] = writes._resolve_display(store, f, str(raw))
                except QueryError:
                    continue  # a field map leaves a reference it cannot resolve empty
            else:
                values[dst], _ = writes.prepare(store, target, {dst: raw}, inserting=True, input_display=True)
                values[dst] = values[dst].get(dst)
        out: dict[str, Any] = {"transform_map": tmap["name"], "table": target, "display_name": "number"}
        try:
            with store.txn():
                keys = [values.get(c) for c in tmap["coalesce"]]
                found = None
                if all(k not in (None, "") for k in keys):
                    where = " AND ".join(f'"{c}" = ?' for c in tmap["coalesce"])
                    hits = store.select(target, where, keys, limit=1)
                    found = hits[0]["sys_id"] if hits else None
                if found:
                    store.update(target, found, values, user=g.user)
                    check_rules(target, "update", found)
                    sys_id, out["status"] = found, "updated"
                else:
                    number = store.next_number(target)
                    if number:
                        values["number"] = number
                    sys_id = store.insert(target, values, user=g.user)
                    check_rules(target, "insert", sys_id)
                    out["status"] = "inserted"
        except Abort as e:
            err = json.loads(e.response.get_data(as_text=True)).get("error", {})
            out.update({"status": "error", "status_message": "Row transform ignored by onBefore script",
                        "error_message": (err.get("message") or "") + ": " + (err.get("detail") or "")})
            return out
        rec = store.get(target, sys_id)
        out.update({"sys_id": sys_id, "display_value": rec.get("number") or "",
                    "record_link": f"{request.host_url.rstrip('/')}/api/now/table/{target}/{sys_id}"})
        return out

    @app.post("/api/now/import/<table>")
    @app.post("/api/now/v1/import/<table>")
    def import_api(table: str) -> Response:
        check_table(table)
        if "sys_import_set_row" not in registry.ancestors(table) or table == "sys_import_set_row":
            return envelope(400, f"Invalid staging table {table}", "The table does not extend sys_import_set_row")
        check_acl(table, "create")
        row = body()
        import_sets["n"] += 1
        iset = f"ISET{import_sets['n']:07d}"
        own = {k: str(v) for k, v in row.items() if k in registry.field_map(table) and not k.startswith("sys_")}
        with store.txn():
            staged = store.insert(table, own | {"sys_import_set": iset, "sys_import_state": "pending"}, user=g.user)
        results = [_transform(m["target"], m, row) for m in registry.TRANSFORM_MAPS.get(table, [])]
        ok = [r for r in results if r["status"] != "error"]
        with store.txn():
            store.update(table, staged, {"sys_import_state": "processed" if len(ok) == len(results) else "error",
                                         "sys_target_table": ok[0]["table"] if ok else None,
                                         "sys_target_sys_id": ok[0]["sys_id"] if ok else None,
                                         "sys_row_error": "; ".join(r.get("error_message", "") for r in results if r["status"] == "error") or None},
                         user=g.user)
        resp = jsonify({"import_set": iset, "staging_table": table, "result": results})
        resp.status_code = 201
        return resp

    # ------------------------------------------------------------ identification and reconciliation (IRE)
    @app.post("/api/now/identifyreconcile")
    def ire_api() -> Response:
        source = request.args.get("sysparm_data_source", "")
        if source not in {v for v, _ in registry.DISCOVERY_SOURCE}:
            return envelope(400, f"Invalid data source {source}", "sysparm_data_source must be a choice of cmdb_ci.discovery_source")
        items = []
        for item in (body().get("items") or []):
            cls = item.get("className", "")
            vals = {k: v for k, v in (item.get("values") or {}).items()}
            out: dict[str, Any] = {"className": cls, "operation": "NO_CHANGE", "sysId": "Unknown", "identifierEntrySysId": "Unknown",
                                   "identificationAttempts": [], "errors": [], "errorCount": 0, "warningCount": 0, "info": [],
                                   "inputIndices": [len(items)], "markers": [], "mergedPayloadIds": []}
            if registry.get(cls) is None or "cmdb_ci" not in registry.ancestors(cls):
                out["errors"].append({"error": "INVALID_INPUT_DATA", "message": f"Invalid className {cls}"})
                out["errorCount"] = 1
                items.append(out)
                continue
            # an instance identifies by a given sys_id first (measured), then by the class's rules
            keys = [k for k in ("sys_id", "serial_number", "name") if vals.get(k)]
            if not keys:
                out["errors"] += [{"error": "MISSING_MATCHING_ATTRIBUTES", "message": f"In payload no values for any identifier entry of {cls}"},
                                  {"error": "ABANDONED", "message": "Abandoning processing the payload"}]
                out["errorCount"] = len(out["errors"])
                items.append(out)
                continue
            vals.pop("sys_id", None) if keys[0] != "sys_id" else None
            converted, _ = writes.prepare(store, cls, {k: v for k, v in vals.items() if k != "sys_id"}, inserting=True,
                                          input_display=False)
            hits = store.select("cmdb_ci", f'"{keys[0]}" = ?', [vals[keys[0]]], limit=1)
            with store.txn():
                if hits:
                    current = store.get(hits[0]["sys_class_name"], hits[0]["sys_id"])
                    changed = {k: v for k, v in converted.items() if str(current.get(k)) != str(v)}
                    if changed:
                        store.update(current["sys_class_name"], current["sys_id"], changed, user=g.user)
                        out["operation"] = "UPDATE"
                    out["sysId"] = current["sys_id"]
                else:
                    out["sysId"] = store.insert(cls, converted | {"discovery_source": source}, user=g.user)
                    out["operation"] = "INSERT"
            out["identifierEntrySysId"] = "mock-identifier-" + keys[0]
            if not out["errors"]:
                del out["errors"]  # an instance leaves the key out when there are none
            items.append(out)
        return jsonify({"result": {"items": items, "relations": [], "additionalCommittedItems": []}})

    # ------------------------------------------------------------ batch api
    @app.post("/api/now/v1/batch")
    @app.post("/api/now/batch")
    def batch_api() -> Response:
        req = request.get_json(silent=True) or {}
        client = app.test_client()
        served = []
        outer = dict(vars(g))  # the sub-requests share the request globals: keep this request's log entry and faults
        for sub in req.get("rest_requests", []):
            headers = {h["name"]: h["value"] for h in sub.get("headers", [])}
            headers["Authorization"] = request.headers.get("Authorization", "")
            headers["X-Mock-Batch"] = str(req.get("batch_request_id", ""))
            data = base64.b64decode(sub["body"]) if sub.get("body") else None
            t0 = time.monotonic()
            r = client.open(sub["url"], method=sub.get("method", "GET"), headers=headers, data=data)
            served.append({
                "id": sub.get("id"), "status_code": r.status_code, "status_text": r.status.partition(" ")[2],
                "headers": [{"name": k, "value": v} for k, v in r.headers.items()],
                "body": base64.b64encode(r.get_data()).decode() if r.get_data() else "",
                "execution_time": int((time.monotonic() - t0) * 1000),
            })
        vars(g).clear()
        vars(g).update(outer)
        return jsonify({"batch_request_id": req.get("batch_request_id"), "serviced_requests": served,
                        "unserviced_requests": []})

    # ------------------------------------------------------------ oauth
    def _token_response(client_id: str, user: str, refresh: str | None = None) -> Response:
        access = auth.issue(user, ttl=ctl.token_ttl)
        refresh = refresh or secrets.token_urlsafe(32)
        ctl.refresh[refresh] = (client_id, user)
        return jsonify({"access_token": access, "refresh_token": refresh, "scope": "useraccount",
                        "token_type": "Bearer", "expires_in": ctl.token_ttl})

    def _b64url_decode(text: str) -> bytes:
        return base64.urlsafe_b64decode(text + "=" * (-len(text) % 4))

    def _jwt_user(client_id: str, assertion: str) -> str:
        """The user of a valid assertion, or an error text starting with '!'."""
        from cryptography.exceptions import InvalidSignature
        from cryptography.hazmat.primitives import hashes, serialization
        from cryptography.hazmat.primitives.asymmetric import padding
        conf = ctl.jwt_clients.get(client_id)
        if conf is None:
            return "!no JWT verifier for this client"
        try:
            h, c, sig = assertion.split(".")
            header, claims = json.loads(_b64url_decode(h)), json.loads(_b64url_decode(c))
            key = serialization.load_pem_public_key(conf["public_pem"].encode())
            key.verify(_b64url_decode(sig), f"{h}.{c}".encode(), padding.PKCS1v15(), hashes.SHA256())
        except InvalidSignature:
            return "!Invalid JWT signature"
        except Exception as e:  # noqa: BLE001
            return f"!Malformed JWT: {type(e).__name__}"
        now = time.time()
        if header.get("alg") != "RS256":
            return "!JWT alg must be RS256"
        if conf.get("kid") and header.get("kid") != conf["kid"]:
            return "!No key for this kid"
        if claims.get("iss") != client_id or claims.get("aud") != client_id:
            return "!JWT iss/aud mismatch"
        if not isinstance(claims.get("exp"), int) or claims["exp"] < now:
            return "!JWT expired"
        if not isinstance(claims.get("iat"), int) or claims["iat"] > now + 5:
            return "!JWT issued in the future"
        jti = claims.get("jti")
        if not jti or jti in ctl.jti_seen:
            return "!JWT jti reused"
        ctl.jti_seen.add(jti)
        user = claims.get("sub", "")
        if user not in auth.users:
            return "!No user with this user_name"
        return user

    @app.get("/oauth_auth.do")
    def oauth_auth() -> Response:
        a = request.args
        client_id, redirect, state = a.get("client_id", ""), a.get("redirect_uri", ""), a.get("state", "")
        if client_id not in ctl.public_clients and client_id not in ctl.clients:
            return _oauth_error(400, "invalid_client", "Unknown client")
        if ctl.redirects.get(client_id) != redirect:  # compared exactly, as ServiceNow does
            return _oauth_error(400, "invalid_request", "redirect_uri does not match the registered one")
        if a.get("response_type") != "code" or a.get("code_challenge_method") != "S256" or not a.get("code_challenge"):
            return _oauth_error(400, "invalid_request", "PKCE with S256 is required")
        sep = "&" if "?" in redirect else "?"
        if ctl.deny_consent:
            target = f"{redirect}{sep}{urlencode({'error': 'access_denied', 'error_description': 'The user denied access', 'state': state})}"
        else:
            code = secrets.token_urlsafe(24)
            ctl.codes[code] = {"client": client_id, "user": ctl.login_as, "redirect": redirect,
                               "challenge": a["code_challenge"]}
            target = f"{redirect}{sep}{urlencode({'code': code, 'state': state})}"
        resp = Response(status=302)
        resp.headers["Location"] = target
        return resp

    def _oauth_error(status: int, error: str, desc: str) -> Response:
        resp = jsonify({"error": error, "error_description": desc})
        resp.status_code = status
        return resp

    @app.post("/oauth_token.do")
    def oauth_token() -> Response:
        f = request.form
        client_id = f.get("client_id", "")
        grant = f.get("grant_type")
        public = client_id in ctl.public_clients and grant in ("authorization_code", "refresh_token") and not f.get("client_secret")
        jwt_open = grant == "urn:ietf:params:oauth:grant-type:jwt-bearer" and not ctl.jwt_clients.get(client_id, {}).get("secret", True)
        if not public and not jwt_open and (ctl.clients.get(client_id) != f.get("client_secret") or not client_id):
            return _oauth_error(401, "access_denied", "Client authentication failed")
        if grant == "authorization_code":
            entry = ctl.codes.pop(f.get("code", ""), None)  # a code works once
            if entry is None or entry["client"] != client_id:
                return _oauth_error(400, "invalid_grant", "Invalid authorization code")
            if entry["redirect"] != f.get("redirect_uri"):
                return _oauth_error(400, "invalid_grant", "redirect_uri does not match")
            verifier = f.get("code_verifier", "").encode()
            import hashlib
            if base64.urlsafe_b64encode(hashlib.sha256(verifier).digest()).rstrip(b"=").decode() != entry["challenge"]:
                return _oauth_error(400, "invalid_grant", "PKCE verification failed")
            return _token_response(client_id, entry["user"])
        if grant == "urn:ietf:params:oauth:grant-type:jwt-bearer":
            user = _jwt_user(client_id, f.get("assertion", ""))
            if user.startswith("!"):
                return _oauth_error(401, "access_denied", user[1:])
            resp = _token_response(client_id, user)
            body = resp.get_json()
            ctl.refresh.pop(body.pop("refresh_token"), None)  # the JWT grant issues no refresh token
            return jsonify(body)
        if grant == "password":
            if auth.users.get(f.get("username", "")) != f.get("password") or not f.get("username"):
                return _oauth_error(401, "access_denied", "Invalid user credentials")
            return _token_response(client_id, f["username"])
        if grant == "client_credentials":
            return _token_response(client_id, ctl.client_users.get(client_id, "admin"))
        if grant == "refresh_token":
            old = f.get("refresh_token", "")
            entry = ctl.refresh.get(old)
            if entry is None or entry[0] != client_id:
                return _oauth_error(401, "invalid_grant", "Invalid refresh token")
            if ctl.rotate_refresh:
                ctl.refresh.pop(old, None)
                return _token_response(client_id, entry[1])
            return _token_response(client_id, entry[1], refresh=old)
        return _oauth_error(400, "unsupported_grant_type", f"Grant type {grant} is not supported by the mock")

    # ------------------------------------------------------------ control
    @app.post("/__mock/reset")
    def mock_reset() -> Response:
        store.reset()
        auth.tokens.clear()
        fresh = Control()
        for k in fresh.__dataclass_fields__:
            setattr(ctl, k, getattr(fresh, k))
        return jsonify({"ok": True})

    @app.get("/__mock/requests")
    def mock_requests() -> Response:
        return jsonify(ctl.log)

    @app.delete("/__mock/requests")
    def mock_requests_clear() -> Response:
        ctl.log.clear()
        return jsonify({"ok": True})

    @app.post("/__mock/config")
    def mock_config() -> Response:
        for k, v in (request.get_json() or {}).items():
            if k in ("max_limit", "max_url", "token_ttl", "no_link"):
                setattr(ctl, k, int(v))
            if k in ("fixed_ms", "cell_ms"):
                setattr(ctl, k, float(v))
            if k in ("deny_consent", "rotate_refresh"):
                setattr(ctl, k, bool(v))
            if k == "revoke_refresh" and v:
                ctl.refresh.clear()
            if k == "login_as":
                ctl.login_as = str(v)
            if k == "jwt_clients":
                ctl.jwt_clients = dict(v)
            if k == "clients":  # {"id": "secret"}, added to the defaults
                ctl.clients.update(v)
            if k == "redirects":
                ctl.redirects.update(v)
            if k == "public_clients":
                ctl.public_clients.update(v)
        return jsonify({"ok": True})

    @app.get("/__mock/follow")
    def mock_follow() -> Response:
        """Where an authorization URL redirects to (the browser step of a headless login), as text."""
        from urllib.parse import urlsplit
        target = urlsplit(request.args.get("url", ""))
        with app.test_request_context(target.path, query_string=target.query):
            resp = oauth_auth()
        return Response(resp.headers.get("Location", ""), mimetype="text/plain")

    @app.post("/__mock/rules")
    def mock_rules() -> Response:
        ctl.rules = list(request.get_json() or [])
        return jsonify({"ok": True})

    @app.post("/__mock/acls")
    def mock_acls() -> Response:
        ctl.acls = list(request.get_json() or [])
        return jsonify({"ok": True})

    @app.post("/__mock/field_acls")
    def mock_field_acls() -> Response:
        ctl.field_acls = list(request.get_json() or [])
        return jsonify({"ok": True})

    @app.post("/__mock/row_acls")
    def mock_row_acls() -> Response:
        ctl.row_acls = list(request.get_json() or [])
        return jsonify({"ok": True})

    @app.post("/__mock/field/remove")
    def mock_field_delete() -> Response:
        """A platform owner deletes a field it added: {table, name}."""
        spec = request.get_json() or {}
        store.remove_field(spec["table"], spec["name"])
        return jsonify({"ok": True})

    @app.post("/__mock/field")
    def mock_field() -> Response:
        """A platform owner adds a field to a table: {table, name, internal_type}."""
        spec = request.get_json() or {}
        store.add_field(spec["table"], registry.Field(spec["name"], spec.get("internal_type", "string"), spec["name"]))
        return jsonify({"ok": True})

    @app.post("/__mock/faults")
    def mock_faults() -> Response:
        ctl.faults = [dict(f) for f in (request.get_json() or [])]
        return jsonify({"ok": True})

    @app.post("/__mock/synthetic")
    def mock_synthetic() -> Response:
        spec = request.get_json() or {}
        name = spec.get("name", "")
        if not name.startswith("u_synth_"):
            return envelope(400, "Synthetic table names must start with u_synth_")
        store.add_synthetic(name, int(spec.get("rows", 1000)), float(spec.get("skew", 0.0)), bool(spec.get("messy")), int(spec.get("wide", 0)))
        return jsonify({"ok": True, "name": name})

    return app
