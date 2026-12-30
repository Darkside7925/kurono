#!/usr/bin/env python3
"""mirror.py ROOT [--port 8099] [--log FILE]  - local stand-in for the Alpine appstream / dl-cdn / deb.debian.org servers.

ROOT holds base/ (served by default) and optional state folders (crc/, v2/ ...) that overlay it:
GET /ctl/state/NAME picks the overlay (NAME "base" = none); GET /ctl/log prints the request counters.
Range requests are honoured (206, a range past the end is cut; one that starts at/after the end gets 416), http/1.1,
Connection: close. Python's http.server does not do Range, hence this file.
"""
import argparse, os, re, sys, threading, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

ROOT = "."
STATE = {"name": "base"}
COUNT = {}
LOCK = threading.Lock()
LOGF = sys.stdout


def log(msg):
    with LOCK:
        LOGF.write("%.3f %s\n" % (time.time(), msg)); LOGF.flush()


class H(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "store-test-mirror"

    def log_message(self, *a):
        pass

    def _send(self, code, body=b"", headers=None):
        self.send_response(code)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        for k, v in (headers or {}).items():
            self.send_header(k, v)
        self.end_headers()
        if body:
            self.wfile.write(body)
        self.close_connection = True

    def do_GET(self):
        path = self.path.split("?")[0]
        if path.startswith("/ctl/state/"):
            name = path[len("/ctl/state/"):]
            if name != "base" and not os.path.isdir(os.path.join(ROOT, name)):
                return self._send(404, b"no such state")
            STATE["name"] = name
            log("STATE %s" % name)
            return self._send(200, b"ok")
        if path == "/ctl/log":
            return self._send(200, ("\n".join("%s %d" % kv for kv in sorted(COUNT.items())) + "\n").encode())
        rel = os.path.normpath(path.lstrip("/"))
        if rel.startswith(".."):
            return self._send(403, b"no")
        full = None
        for d in ([STATE["name"]] if STATE["name"] != "base" else []) + ["base"]:
            cand = os.path.join(ROOT, d, rel)
            if os.path.isfile(cand):
                full = cand
                break
        if not full:
            log("404 %s" % path)
            return self._send(404, b"not found")
        data = open(full, "rb").read()
        with LOCK:
            COUNT[path] = COUNT.get(path, 0) + 1
        rng = self.headers.get("Range")
        if rng:
            m = re.match(r"bytes=(\d+)-(\d*)", rng)
            if m:
                a = int(m.group(1)); b = int(m.group(2)) if m.group(2) else len(data) - 1
                if a >= len(data):
                    return self._send(416, b"", {"Content-Range": "bytes */%d" % len(data)})
                b = min(b, len(data) - 1)
                log("206 %s %d-%d" % (path, a, b))
                return self._send(206, data[a:b + 1], {"Content-Range": "bytes %d-%d/%d" % (a, b, len(data))})
        log("200 %s" % path)
        self._send(200, data)


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("root"); ap.add_argument("--port", type=int, default=8099); ap.add_argument("--log")
    a = ap.parse_args()
    ROOT = a.root
    if a.log:
        LOGF = open(a.log, "w")
    ThreadingHTTPServer(("0.0.0.0", a.port), H).serve_forever()
