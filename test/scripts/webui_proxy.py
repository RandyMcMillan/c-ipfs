#!/usr/bin/env python3
"""Same-origin webui test proxy (#45).

Serves the official ipfs-webui dist from disk and forwards /api/v0/* to a
running daemon, so the unmodified webui (which calls same-origin /api/v0)
runs against c-ipfs — or any kubo-compatible binary — with no CORS setup.

  python3 test/scripts/webui_proxy.py [port] [dist-dir] [api-origin]
  defaults: 8899 /tmp/webui-dist http://127.0.0.1:5001

Stdlib only; used by test_webui_full.sh and handy for manual browser runs.
"""
import http.server, socketserver, urllib.request, urllib.error, sys, os

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8899
DISK = sys.argv[2] if len(sys.argv) > 2 else "/tmp/webui-dist"
API = sys.argv[3] if len(sys.argv) > 3 else "http://127.0.0.1:5001"


class Handler(http.server.SimpleHTTPRequestHandler):
    def __init__(self, *a, **kw):
        super().__init__(*a, directory=DISK, **kw)

    def log_message(self, fmt, *args):
        sys.stderr.write("[webui] %s\n" % (fmt % args))

    def _proxy(self):
        length = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(length) if length else None
        req = urllib.request.Request(API + self.path, data=body, method=self.command)
        for k, v in self.headers.items():
            if k.lower() not in ("host", "content-length", "connection"):
                req.add_header(k, v)
        try:
            with urllib.request.urlopen(req, timeout=60) as resp:
                data = resp.read()
                self.send_response(resp.status)
                for k, v in resp.headers.items():
                    if k.lower() not in ("transfer-encoding", "connection", "content-length"):
                        self.send_header(k, v)
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)
        except urllib.error.HTTPError as e:
            data = e.read()
            self.send_response(e.code)
            self.send_header("Content-Type", e.headers.get("Content-Type", "application/json"))
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)
        except Exception as e:
            msg = ('{"Message":"proxy: %s","Code":0,"Type":"error"}' % e).encode()
            self.send_response(502)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(msg)))
            self.end_headers()
            self.wfile.write(msg)

    def do_GET(self):
        if self.path.startswith("/api/v0"):
            return self._proxy()
        # SPA fallback: unknown non-file paths serve index.html
        path = self.translate_path(self.path)
        if not os.path.exists(path.split("?")[0]) and "." not in os.path.basename(self.path.split("?")[0]):
            self.path = "/index.html"
        return super().do_GET()

    do_POST = _proxy
    do_PUT = _proxy
    do_DELETE = _proxy


socketserver.ThreadingTCPServer.allow_reuse_address = True
with socketserver.ThreadingTCPServer(("", PORT), Handler) as httpd:
    print(f"webui+proxy on :{PORT} (dist {DISK}) -> {API}", flush=True)
    httpd.serve_forever()
