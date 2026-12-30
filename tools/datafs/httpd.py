#!/usr/bin/env python3
# httpd.py DIR PORTFILE [REQLOG] - tiny static HTTP server for kurono.gui.script.
# Binds 0.0.0.0 on an ephemeral port (port 0) and writes the chosen port to PORTFILE, so several
# test runs on the same machine never share a fixed port. REQLOG (if given) receives one line
# per request (method + path) so a test page's fetch() can report data back to the host.
import http.server
import os
import socketserver
import sys

LOG = None


class Handler(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def log_request(self, code="-", size="-"):
        if LOG is not None:
            try:
                LOG.write("%s %s %s\n" % (self.command, self.path, code))
                LOG.flush()
            except Exception:
                pass


def main():
    global LOG
    root = sys.argv[1]
    portfile = sys.argv[2]
    if len(sys.argv) > 3:
        LOG = open(sys.argv[3], "a")
    os.chdir(root)
    socketserver.ThreadingTCPServer.allow_reuse_address = True
    with socketserver.ThreadingTCPServer(("0.0.0.0", 0), Handler) as srv:
        port = srv.server_address[1]
        with open(portfile, "w") as f:
            f.write("%d\n" % port)
        srv.serve_forever()


if __name__ == "__main__":
    main()
