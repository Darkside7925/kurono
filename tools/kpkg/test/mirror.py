#!/usr/bin/env python3
"""mirror.py - a local stand-in for kurono.satorut.com/packages for the kpkg tests.

    mirror.py ROOT [--port 8099] [--log FILE]

ROOT holds packages/... as on the server plus states/<name>/index.json{,.sig}.
GET /ctl/state/<name> picks which index pair is served as /packages/index.json{,.sig};
GET /ctl/log prints the byte counters. Range requests are honoured (206), plain http/1.1, Connection: close.
Python's http.server does not do Range, hence this file.
"""
import argparse, os, re, sys, threading, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

ROOT = "."
STATE = {"name": "idx1"}
FAULT = {}          # {"sub": path substring, "bytes": n}: the next matching request is cut after n bytes
BYTES = {}
LOCK = threading.Lock()
LOGF = sys.stdout


def log(msg):
    with LOCK:
        LOGF.write("%.3f %s\n" % (time.time(), msg))
        LOGF.flush()


class H(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "kpkg-test-mirror"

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
            if not os.path.isdir(os.path.join(ROOT, "states", name)):
                return self._send(404, b"no such state")
            STATE["name"] = name
            log("STATE %s" % name)
            return self._send(200, b"ok")
        if path.startswith("/ctl/fault/"):
            sub, _, n = path[len("/ctl/fault/"):].partition("/")
            FAULT.clear()
            FAULT.update({"sub": sub, "bytes": int(n or 0)})
            log("FAULT armed for %s after %s bytes" % (sub, n))
            return self._send(200, b"ok")
        if path == "/ctl/log":
            body = "\n".join("%s %d" % kv for kv in sorted(BYTES.items())).encode()
            return self._send(200, body)
        if path in ("/packages/index.json", "/packages/index.json.sig"):
            fn = os.path.join(ROOT, "states", STATE["name"], path.rsplit("/", 1)[1])
        else:
            if ".." in path or not path.startswith(("/packages/", "/system/")):
                return self._send(404, b"nope")
            fn = os.path.join(ROOT, path.lstrip("/"))
        if not os.path.isfile(fn):
            log("404 %s" % path)
            return self._send(404, b"not found")
        size = os.path.getsize(fn)
        rng = self.headers.get("Range")
        start, end, code = 0, size - 1, 200
        hdrs = {"Accept-Ranges": "bytes"}
        if rng:
            m = re.match(r"bytes=(\d+)-(\d*)$", rng)
            if not m:
                return self._send(416, b"bad range")
            start = int(m.group(1))
            end = int(m.group(2)) if m.group(2) else size - 1
            end = min(end, size - 1)
            if start > end:
                return self._send(416, b"unsatisfiable")
            code = 206
            hdrs["Content-Range"] = "bytes %d-%d/%d" % (start, end, size)
        n = end - start + 1
        self.send_response(code)
        self.send_header("Content-Length", str(n))
        self.send_header("Connection", "close")
        for k, v in hdrs.items():
            self.send_header(k, v)
        self.end_headers()
        sent = 0
        cut = None
        if FAULT and FAULT["sub"] in path:
            cut = FAULT["bytes"]
            FAULT.clear()
        try:
            with open(fn, "rb") as f:
                f.seek(start)
                while sent < n:
                    if cut is not None and sent >= cut:
                        log("FAULT: dropping %s after %d bytes" % (path, sent))
                        self.wfile.flush()
                        self.connection.shutdown(2)
                        self.connection.close()
                        break
                    b = f.read(min(65536, n - sent if cut is None else min(n - sent, max(1, cut - sent))))
                    if not b:
                        break
                    self.wfile.write(b)
                    sent += len(b)
        except (BrokenPipeError, ConnectionResetError):
            pass
        with LOCK:
            BYTES[path] = BYTES.get(path, 0) + sent
        log("GET %s %s -> %d (%d bytes)" % (path, rng or "-", code, sent))
        self.close_connection = True


def main():
    global ROOT, LOGF
    ap = argparse.ArgumentParser()
    ap.add_argument("root")
    ap.add_argument("--port", type=int, default=8099)
    ap.add_argument("--log", default="")
    a = ap.parse_args()
    ROOT = a.root
    if a.log:
        LOGF = open(a.log, "w")
    srv = ThreadingHTTPServer(("0.0.0.0", a.port), H)
    srv.daemon_threads = True
    log("listening on %d root %s" % (a.port, ROOT))
    srv.serve_forever()


if __name__ == "__main__":
    main()
