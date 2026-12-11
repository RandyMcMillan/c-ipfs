#!/usr/bin/env python3
"""Serve the c-ipfs WASM playground (docs/wasm/) locally with correct MIME types."""

import argparse
import functools
import http.server
import pathlib
import sys
import threading
import webbrowser

REQUIRED_FILES = ("index.html", "cipfs-codec.mjs", "cipfs-codec-glue.mjs", "cipfs-codec.wasm")


class WasmRequestHandler(http.server.SimpleHTTPRequestHandler):
    extensions_map = {
        **http.server.SimpleHTTPRequestHandler.extensions_map,
        ".wasm": "application/wasm",
        ".mjs": "text/javascript",
        ".js": "text/javascript",
        ".json": "application/json",
        ".html": "text/html; charset=utf-8",
        ".car": "application/vnd.ipld.car",
    }

    def end_headers(self):
        self.send_header("Cache-Control", "no-store")
        super().end_headers()


def main():
    repo_root = pathlib.Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8088)
    parser.add_argument("--dir", type=pathlib.Path, default=repo_root / "docs" / "wasm")
    parser.add_argument("--open", action="store_true", help="open the playground in the default browser")
    parser.add_argument("--check", action="store_true", help="verify bundle + bind the port, then exit 0")
    args = parser.parse_args()

    root = args.dir.resolve()
    missing = [name for name in REQUIRED_FILES if not (root / name).is_file()]
    if missing:
        print(f"error: {root} is missing {', '.join(missing)} (run: make wasm-build)", file=sys.stderr)
        return 1

    handler = functools.partial(WasmRequestHandler, directory=str(root))
    try:
        server = http.server.ThreadingHTTPServer((args.host, args.port), handler)
    except OSError as exc:
        print(f"error: cannot bind {args.host}:{args.port}: {exc}", file=sys.stderr)
        return 1

    url = f"http://{args.host}:{server.server_address[1]}/"
    if args.check:
        print(f"ok: {root} bundle complete; bound {url}")
        server.server_close()
        return 0

    print(f"Serving c-ipfs WASM playground at {url} (Ctrl-C to stop)", flush=True)
    if args.open:
        threading.Timer(0.2, lambda: webbrowser.open(url)).start()
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nStopped.")
    finally:
        server.server_close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
