#!/usr/bin/env python3
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
"""Local upstream stub for gateway_e2e.sh.

Mimics the parts of the TailRemote Windows host the gateway must satisfy:
  * every request head is appended to GW_STUB_RECORD (JSON lines) so the test
    can inspect exactly what the gateway forwarded;
  * GET /page returns HTML holding a module script (helper injection probe);
  * GET /redir redirects to this stub's own origin, /redir-other to a foreign
    origin (Location rewrite probe), /setcookie answers owned + foreign
    Set-Cookie headers (cookie stripping probe);
  * POST /api/offer refuses with 403 "Open this action from TailRemote." when
    Origin is not exactly "http://127.0.0.1:<this stub's port>" - the same
    origin rule the real host applies - and otherwise answers 400
    "Unsupported frame rate", proving the origin check passed.

Usage: GW_STUB_RECORD=/path/records.jsonl python3 gw_upstream_stub.py PORT
"""
import json
import os
import sys
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

RECORD_PATH = os.environ["GW_STUB_RECORD"]
RECORD_LOCK = threading.Lock()


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        pass

    def _record(self):
        rec = {
            "method": self.command,
            "path": self.path,
            "headers": [[k, v] for k, v in self.headers.items()],
        }
        with RECORD_LOCK:
            with open(RECORD_PATH, "a", encoding="utf-8") as fh:
                fh.write(json.dumps(rec) + "\n")

    def _send(self, code, ctype, body, extra_headers=None):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        for k, v in extra_headers or []:
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        self._record()
        path = self.path.split("?", 1)[0]
        if path == "/page":
            body = (
                b'<!doctype html><html><head><title>stub</title></head><body>'
                b"<h1>stub page</h1>"
                b'<script type="module">console.log("stub module")</script>'
                b"</body></html>"
            )
            self._send(200, "text/html; charset=utf-8", body)
        elif path == "/echo":
            self._send(200, "application/json", b'{"ok":true}')
        elif path == "/redir":
            here = "http://127.0.0.1:%d" % self.server.server_address[1]
            self._send(302, "text/plain", b"redirecting",
                       [("Location", here + "/next?a=1")])
        elif path == "/redir-other":
            self._send(302, "text/plain", b"redirecting",
                       [("Location", "http://example.invalid:9/elsewhere?b=2")])
        elif path == "/setcookie":
            self._send(200, "application/json", b'{"cookies":true}', [
                ("Set-Cookie", "tr_direct=SECRET; Path=/"),
                ("Set-Cookie", "other=1"),
                ("Set-Cookie", "a=1, tr_direct=HIDDEN; Path=/"),
            ])
        else:
            self._send(404, "text/plain", b"not found")

    def do_HEAD(self):
        self._record()
        # A HEAD response carries the headers of the GET form but no body:
        # the gateway must not wait for the announced Content-Length bytes.
        self.send_response(200)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Content-Length", "1234")
        self.send_header("Connection", "close")
        self.end_headers()

    def do_POST(self):
        self._record()
        length = int(self.headers.get("Content-Length", "0") or 0)
        if length:
            self.rfile.read(length)
        path = self.path.split("?", 1)[0]
        if path == "/api/offer":
            expected = "http://127.0.0.1:%d" % self.server.server_address[1]
            if self.headers.get("Origin", "") != expected:
                self._send(403, "application/json",
                           b'{"error":"Open this action from TailRemote."}')
                return
            self._send(400, "application/json", b'{"error":"Unsupported frame rate"}')
            return
        self._send(404, "text/plain", b"not found")


def main():
    port = int(sys.argv[1])
    srv = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    srv.daemon_threads = True
    print("stub listening on 127.0.0.1:%d" % port, flush=True)
    srv.serve_forever()


if __name__ == "__main__":
    main()
