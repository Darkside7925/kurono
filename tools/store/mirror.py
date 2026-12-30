# caching mirror of dl-cdn.alpinelinux.org for the qemu guest (http://10.0.2.2:PORT/alpine/...)
import http.server, os, sys, urllib.request, shutil, threading, time
ROOT = os.environ.get('MIRROR_DIR', os.path.expanduser('~/.cache/kurono-alpine'))
UP = 'https://dl-cdn.alpinelinux.org'
locks = {}
glock = threading.Lock()
class H(http.server.BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.0'
    def do_GET(self):
        p = self.path.split('?')[0]
        if '..' in p or not p.startswith('/alpine/'):
            self.send_error(404); return
        f = ROOT + p
        with glock: lk = locks.setdefault(f, threading.Lock())
        with lk:
            stale = f.endswith('APKINDEX.tar.gz') and os.path.exists(f) and time.time() - os.path.getmtime(f) > 86400
            if not os.path.exists(f) or stale:
                os.makedirs(os.path.dirname(f), exist_ok=True)
                try:
                    with urllib.request.urlopen(UP + p, timeout=120) as r, open(f + '.part', 'wb') as o:
                        shutil.copyfileobj(r, o)
                    os.replace(f + '.part', f)
                except Exception as e:
                    sys.stderr.write('fetch fail %s %s\n' % (p, e))
                    if not os.path.exists(f):
                        self.send_error(502); return
        self.send_response(200)
        self.send_header('Content-Length', str(os.path.getsize(f)))
        self.end_headers()
        with open(f, 'rb') as i: shutil.copyfileobj(i, self.wfile)
    def log_message(self, *a): pass
http.server.ThreadingHTTPServer(('0.0.0.0', int(sys.argv[1]) if len(sys.argv) > 1 else 8765), H).serve_forever()
