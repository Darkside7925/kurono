import socketserver, sys, threading
PAT = bytes(((i * 7 + (i >> 11)) & 255) for i in range(4 << 20))
class H(socketserver.StreamRequestHandler):
    timeout = 30
    def handle(self):
        try:
            line = self.rfile.readline().split()
            n = 0
            while True:
                h = self.rfile.readline()
                if h in (b'\r\n', b'\n', b''): break
                if h.lower().startswith(b'content-length:'): n = int(h.split()[1])
            path = line[1].decode()
            if path.startswith('/p/'):
                k = int(path[3:])
                self.wfile.write(b'HTTP/1.0 200 OK\r\nContent-Length: %d\r\n\r\n' % k + PAT[:k])
            elif path == '/u':
                b = self.rfile.read(n)
                ok = len(b) == n and b == PAT[:n]
                self.wfile.write(b'HTTP/1.0 200 OK\r\n\r\n' + (b'OK' if ok else b'BAD'))
                if not ok: print('bad upload', len(b), n, file=sys.stderr, flush=True)
            else:
                data = open(sys.argv[2] + path, 'rb').read()
                self.wfile.write(b'HTTP/1.0 200 OK\r\nContent-Length: %d\r\n\r\n' % len(data) + data)
        except Exception as e:
            print('srv', e, file=sys.stderr, flush=True)
class S(socketserver.ThreadingMixIn, socketserver.TCPServer):
    allow_reuse_address = True; daemon_threads = True; request_queue_size = 128
S(('0.0.0.0', int(sys.argv[1])), H).serve_forever()
