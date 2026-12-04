"""HTTP/1.1 with keep-alive, as an instance speaks it: whether a client reuses connections must be visible.

Werkzeug's own handler closes every connection (it discards whatever follows a request), so run_wsgi is replaced.
"""

from __future__ import annotations

import io

from werkzeug.serving import WSGIRequestHandler, make_server


class KeepAliveHandler(WSGIRequestHandler):
    protocol_version = "HTTP/1.1"
    timeout = 120

    def run_wsgi(self) -> None:
        body = self.rfile.read(int(self.headers.get("Content-Length") or 0))
        environ = self.make_environ()
        environ["wsgi.input"] = io.BytesIO(body)
        self.environ = environ
        started: list = []

        def start_response(status, headers, exc_info=None):
            started[:] = [status, headers]
            return lambda data: None

        app_iter = self.server.app(environ, start_response)
        chunks, broken = [], False
        try:
            for chunk in app_iter:
                chunks.append(chunk)
        except ConnectionError:  # the "drop" fault: promise a body, then go away
            broken = True
        data = b"".join(chunks)
        status, headers = started
        code, _, reason = status.partition(" ")
        try:
            self._answer(code, reason, headers, data, broken)
        except OSError:  # the "close_before" fault, or a client that left
            self.close_connection = True
        if broken:
            self.close_connection = True
        if hasattr(app_iter, "close"):
            app_iter.close()

    def _answer(self, code: str, reason: str, headers, data: bytes, broken: bool) -> None:
        self.send_response(int(code), reason)
        for k, v in headers:
            if k.lower() not in ("connection", "content-length") or (broken and k.lower() == "content-length"):
                self.send_header(k, v)
        if not broken and code != "204":
            self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(data)
        self.wfile.flush()


def serve(app, host: str, port: int, **kw):
    return make_server(host, port, app, threaded=True, request_handler=KeepAliveHandler, **kw)
