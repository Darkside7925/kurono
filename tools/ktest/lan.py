# lan.py: a little lan on this pc for two Kurono machines: a bridge with two taps, a dhcp server and the
# signalling server the call pages use (long poll). netem() makes the path lossy and late.
import json, os, socket, struct, subprocess, threading, time
from http.server import ThreadingHTTPServer, SimpleHTTPRequestHandler
import functools

BR, NET, ME = 'kbr-ktest', '10.99.0.', '10.99.0.1'
TAPS = ['ktap-a', 'ktap-b']
HERE = os.path.dirname(os.path.realpath(__file__))


def sh(*a):
    subprocess.run(a, check=True, capture_output=True)


def up():
    down()
    sh('ip', 'link', 'add', BR, 'type', 'bridge')
    sh('ip', 'addr', 'add', ME + '/24', 'dev', BR)
    sh('ip', 'link', 'set', BR, 'up')
    for t in TAPS:
        sh('ip', 'tuntap', 'add', t, 'mode', 'tap')
        sh('ip', 'link', 'set', t, 'master', BR)
        sh('ip', 'link', 'set', t, 'up')


def down():
    for t in TAPS + [BR]:
        subprocess.run(['ip', 'link', 'del', t], capture_output=True)


def netem(delay_ms, jitter_ms, loss_pct):
    """on both taps: what each machine receives is late and partly lost"""
    for t in TAPS:
        sh('tc', 'qdisc', 'replace', 'dev', t, 'root', 'netem', 'delay', '%dms' % delay_ms, '%dms' % jitter_ms,
           'loss', '%g%%' % loss_pct)


def dhcp(stop):
    """OFFER and ACK for any client on the bridge: 10.99.0.<last byte of its mac>"""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    s.setsockopt(socket.SOL_SOCKET, 25, BR.encode())        # SO_BINDTODEVICE
    s.bind(('', 67))
    s.settimeout(0.5)
    mask, me = socket.inet_aton('255.255.255.0'), socket.inet_aton(ME)
    while not stop.is_set():
        try:
            p, _ = s.recvfrom(2048)
        except socket.timeout:
            continue
        if len(p) < 240 or p[0] != 1:
            continue
        opts, i = {}, 240
        while i < len(p) and p[i] != 255:
            if p[i] == 0:
                i += 1
                continue
            opts[p[i]] = p[i + 2:i + 2 + p[i + 1]]
            i += 2 + p[i + 1]
        kind = opts.get(53, b'\0')[0]
        if kind not in (1, 3):
            continue
        ip = socket.inet_aton(NET + str(p[33]))
        r = bytearray(p[:240])
        r[0] = 2
        r[16:20], r[20:24] = ip, me
        o = bytes([53, 1, 2 if kind == 1 else 5]) + b'\x36\x04' + me + b'\x33\x04' + struct.pack('>I', 86400) + \
            b'\x01\x04' + mask + b'\x03\x04' + me + b'\x06\x04' + me + b'\xff'
        s.sendto(bytes(r) + o, ('255.255.255.255', 68))


class Signal:
    """GET /p?to=NAME&m=... puts a message in NAME's box, GET /g?me=NAME waits for one, /s?m=... is a report"""
    def __init__(self):
        self.box, self.cv, self.reports, self.log = {}, threading.Condition(), [], []

    def handler(self):
        sig = self

        class H(SimpleHTTPRequestHandler):
            def log_message(self, *a):
                pass

            def reply(self, body):
                self.send_response(200)
                self.send_header('Content-Type', 'application/json')
                self.send_header('Content-Length', str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def do_POST(self):
                sig.log.append('POST ' + self.path)
                body = self.rfile.read(int(self.headers.get('Content-Length', 0)))
                path, _, q = self.path.partition('?')
                who = q.split('=')[-1]
                if path == '/p':
                    with sig.cv:
                        sig.box.setdefault(who, []).append(json.loads(body))
                        sig.cv.notify_all()
                elif path == '/s':
                    sig.reports.append((time.time(), who, body.decode(errors='replace')))
                self.reply(b'{}')

            def do_GET(self):
                path, _, q = self.path.partition('?')
                sig.log.append('GET ' + self.path)
                if path != '/g':
                    return SimpleHTTPRequestHandler.do_GET(self)
                who = q.split('=')[-1]
                with sig.cv:
                    sig.cv.wait_for(lambda: sig.box.get(who), 20)
                    out = sig.box.pop(who, [])
                self.reply(json.dumps(out).encode())
        return H


class Lan:
    def __init__(self, port=8600):
        up()
        self.stop, self.sig, self.port = threading.Event(), Signal(), port
        self.url = 'http://%s:%d/' % (ME, port)
        threading.Thread(target=dhcp, args=(self.stop,), daemon=True).start()
        self.srv = ThreadingHTTPServer((ME, port), functools.partial(self.sig.handler(), directory=HERE + '/web'))
        self.srv.daemon_threads = True
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()

    def nic(self, i):
        return ['-netdev', 'tap,id=n0,ifname=%s,script=no,downscript=no' % TAPS[i],
                '-device', 'e1000,netdev=n0,romfile=,mac=52:54:00:99:00:%02x' % (10 + i)]

    def close(self):
        self.stop.set()
        self.srv.shutdown()
        down()
