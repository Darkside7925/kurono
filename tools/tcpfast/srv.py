#!/usr/bin/env python3
# the peer of tcpbench, inside the netbox namespace. srv.py PORT DIR
import array, os, socket, socketserver, sys, threading, time, urllib.parse
port, W = int(sys.argv[1]), sys.argv[2]
PAT = array.array('I', ((i * 0x9E3779B1) & 0xffffffff for i in range(17 << 20))).tobytes()   # 68 MiB
M = memoryview(PAT)
state = {'mark': None, 'ctl': ''}
lock = threading.Lock()

def stats():
    try: return [int(x) for x in open(W + '/stat').read().split()]
    except Exception: return [0] * 10

def qcpu():
    try:
        pid = int(open(W + '/qpid').read())
        f = open('/proc/%d/stat' % pid).read().rsplit(')', 1)[1].split()
        return (int(f[11]) + int(f[12])) / os.sysconf('SC_CLK_TCK')
    except Exception: return 0.0

def log(s):
    with lock:
        open(W + '/results', 'a').write(s + '\n')

class H(socketserver.StreamRequestHandler):
    timeout = 60
    def handle(self):
        try:
            line = self.rfile.readline().split()
            n = 0
            while True:
                h = self.rfile.readline()
                if h in (b'\r\n', b'\n', b''): break
                if h.lower().startswith(b'content-length:'): n = int(h.split()[1])
            path = line[1].decode()
            u = urllib.parse.urlsplit(path)
            body = b'OK'
            if u.path.startswith('/d/'):
                k = int(u.path[3:])
                self.wfile.write(b'HTTP/1.0 200 OK\r\nContent-Length: %d\r\n\r\n' % k)
                self.wfile.flush()
                self.connection.sendall(M[:k])
                return
            if u.path == '/u':
                got = 0
                ok = True
                while got < n:
                    b = self.rfile.read1(min(1 << 16, n - got))
                    if not b: break
                    if b != M[got:got + len(b)]:
                        ok = False
                        log('server: WRONG upload byte near %d of %d' % (got, n))
                        break
                    got += len(b)
                body = b'OK' if ok and got == n else b'BAD'
                if body != b'OK': log('server: upload ended at %d of %d' % (got, n))
            elif u.path == '/ctl':
                state['ctl'] = u.query
                open(W + '/ctl', 'w').write(u.query + '\n')
                time.sleep(0.2)
            elif u.path == '/log':
                log(u.query)
            elif u.path == '/mark':
                time.sleep(0.25)
                state['mark'] = (stats(), qcpu(), time.time())
            elif u.path == '/res':
                what, size, ok, ms = u.query.split(',')
                time.sleep(0.25)
                s1, c1, t1 = stats(), qcpu(), time.time()
                s0, c0, t0 = state['mark']
                d = [b - a for a, b in zip(s0, s1)]
                seg, rt = (d[0], d[1]) if what == 'up' else (d[2], d[3])
                if what.startswith('many'): seg, rt = d[0] + d[2], d[1] + d[3]
                rate = int(size) / 1048576 / (int(ms) / 1000 or 1e-3)
                log('%-8s %9s %-3s %7s ms %8.2f MB/s cpu %3.0f%% segs %d retrans %d dropped %d/%d qdrop %d/%d [%s]' %
                    (what, size, ok, ms, rate, 100 * (c1 - c0) / (t1 - t0), seg, rt, d[4], d[5], d[6], d[7], state['ctl']))
            elif u.path.startswith('/f/'):
                body = open(W + '/' + os.path.basename(u.path), 'rb').read()
            self.wfile.write(b'HTTP/1.0 200 OK\r\nContent-Length: %d\r\n\r\n' % len(body) + body)
        except Exception as e:
            log('server: %r %r' % (e, locals().get('path')))

class S(socketserver.ThreadingMixIn, socketserver.TCPServer):
    allow_reuse_address = True; daemon_threads = True; request_queue_size = 512
    address_family = socket.AF_INET6
    def server_bind(self):
        self.socket.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 0)
        super().server_bind()
S(('::', port), H).serve_forever()
