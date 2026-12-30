#!/usr/bin/env python3
# drive device_del/device_add cycles for a running Kurono QEMU.
import socket, json, sys, time, os, re, subprocess, signal
qmp, log = sys.argv[1], sys.argv[2]
btemu, uvc, outdir, tag = sys.argv[3], sys.argv[4], sys.argv[5], sys.argv[6]
bt_rounds, cam_rounds = int(sys.argv[7]), int(sys.argv[8])
bt_port0, cam_port0 = int(sys.argv[9]), int(sys.argv[10])
BTPORT = bt_port0; CAMPORT = cam_port0
bt_procs = []
cam_procs = []
class Q:
    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX); self.s.connect(path)
        self.f = self.s.makefile('rw'); self.f.readline(); self.cmd('qmp_capabilities')
    def cmd(self, op, args=None):
        d = {'execute': op}
        if args is not None: d['arguments'] = args
        self.f.write(json.dumps(d) + '\n'); self.f.flush()
        while True:
            line = self.f.readline()
            if not line: raise RuntimeError('qmp closed')
            r = json.loads(line)
            if 'return' in r or 'error' in r:
                if 'error' in r: raise RuntimeError(str(r['error']))
                return r['return']
class L:
    def __init__(self, path):
        self.path = path; self.pos = 0
        while not os.path.exists(path): time.sleep(.05)
    def _read(self):
        with open(self.path, 'rb') as f:
            f.seek(self.pos); return f.read()
    def wait_all(self, sub, timeout=90):
        end = time.time() + timeout; needle = sub.encode()
        while time.time() < end:
            if os.path.exists(self.path):
                with open(self.path, 'rb') as f: data = f.read()
                if needle in data: return data.decode('utf-8', 'replace')
            time.sleep(.05)
        raise TimeoutError('log wait-all: ' + sub)
    def mark(self):
        with open(self.path, 'rb') as f:
            f.seek(0, 2); self.pos = f.tell()
    def wait(self, sub, timeout=90):
        end = time.time() + timeout; needle = sub.encode()
        while time.time() < end:
            if os.path.exists(self.path):
                data = self._read()
                if needle in data:
                    idx = data.find(needle)
                    eol = data.find(b'\n', idx)
                    self.pos += (eol + 1) if eol >= 0 else len(data)
                    return data.decode('utf-8', 'replace')
            time.sleep(.05)
        raise TimeoutError('log wait: ' + sub)
    def lines(self, delay=0.0):
        time.sleep(delay)
        return self._read().decode('utf-8', 'replace').splitlines()

def stable_census(l, need=3, timeout=30):
    vals = []; end = time.time() + timeout
    while time.time() < end:
        data = l._read()
        if data:
            l.pos += len(data)
            for line in data.decode('utf-8', 'replace').splitlines():
                m = re.search(r'states=(\d+) slots=(\d+) eps=(\d+)', line)
                if not m: continue
                v = tuple(int(x) for x in m.groups())
                if vals and vals[-1] == v: vals.append(v)
                else: vals = [v]
                if len(vals) >= need:
                    return line
        time.sleep(.05)
    raise TimeoutError('stable census')

def spawn(path, args, logpath, procs):
    f = open(logpath, 'ab')
    p = subprocess.Popen([path] + args, stdout=f, stderr=subprocess.STDOUT)
    procs.append((p, f))
    return p

def add_chardev(q, cid, port):
    for _ in range(40):
        try:
            q.cmd('chardev-add', {'id': cid, 'backend': {'type': 'socket', 'data': {
                'addr': {'type': 'inet', 'data': {'host': '127.0.0.1', 'port': str(port)}}, 'server': False}}})
            return
        except Exception:
            time.sleep(.05)
    raise RuntimeError('chardev-add failed ' + cid)

def stop_old(procs):
    time.sleep(.2)
    for p, f in procs:
        if p.poll() is None:
            try: p.wait(timeout=1.0)
            except Exception: p.kill(); p.wait()

while not os.path.exists(qmp): time.sleep(.1)
q = Q(qmp); l = L(log)
l.wait_all('[bt] ready', 90)
l.wait_all('[camera] usb camera started', 90)
l.mark()
base_census = stable_census(l, 3, 30)
print('BASE ' + base_census, flush=True)
l.mark()
last_bt = last_uvc = None
bt_ok = cam_ok = 0
for i in range(1, bt_rounds + 1):
    q.cmd('device_del', {'id': 'btdev'})
    d = l.wait('[usbbr] gone', 30)
    print('gone-bt ' + [x for x in d.splitlines() if '[usbbr] gone' in x][-1], flush=True)
    stop_old(bt_procs)
    BTPORT += 1
    p = spawn(btemu, [str(BTPORT), '-intel', '-legacy'], os.path.join(outdir, tag + '.btemu.log'), bt_procs)
    time.sleep(.25)
    add_chardev(q, 'btc', BTPORT)
    q.cmd('device_add', {'driver': 'usb-redir', 'id': 'btdev', 'chardev': 'btc', 'bus': 'xh2.0'})
    d = l.wait('[usbbr] open bt', 45)
    last_bt = [x for x in d.splitlines() if '[usbbr] open bt' in x][-1]
    print('bt=%d %s' % (i, last_bt), flush=True)
    bt_ok += 1
    l.wait('[usbbr] config 1, 3 endpoints ready', 25)
time.sleep(3)
l.mark()
for i in range(1, cam_rounds + 1):
    q.cmd('device_del', {'id': 'camdev'})
    d = l.wait('[usbbr] gone', 30)
    print('gone-cam ' + [x for x in d.splitlines() if '[usbbr] gone' in x][-1], flush=True)
    stop_old(cam_procs)
    CAMPORT += 1
    p = spawn(uvc, [str(CAMPORT)], os.path.join(outdir, tag + '.uvc.log'), cam_procs)
    time.sleep(.25)
    add_chardev(q, 'camc', CAMPORT)
    q.cmd('device_add', {'driver': 'usb-redir', 'id': 'camdev', 'chardev': 'camc', 'bus': 'xh2.0'})
    d = l.wait('[usbbr] open uvc', 30)
    last_uvc = [x for x in d.splitlines() if '[usbbr] open uvc' in x][-1]
    print('cam=%d %s' % (i, last_uvc), flush=True)
    cam_ok += 1
    l.wait('[usbbr] config 1, 0 endpoints ready', 20)
end_census = stable_census(l, 3, 30)
print('END ' + end_census, flush=True)
lines = l.lines(0)
op = [x for x in lines if '[usbbr] open' in x or '[usbbr] gone' in x or '[usbbr] release' in x]
for x in op[-12:]: print('TRACE ' + x, flush=True)
def counts(x):
    m = re.search(r'states=(\d+) slots=(\d+) eps=(\d+)', x)
    return tuple(int(v) for v in m.groups()) if m else None
bc, ec = counts(base_census), counts(end_census)
with open(log, 'rb') as f: full = f.read().decode('utf-8', 'replace')
bad16 = 'open failed -16' in full
ok = (bc is not None and bc == ec and bt_ok == bt_rounds and cam_ok == cam_rounds
      and last_bt is not None and last_uvc is not None and not bad16)
print('[unplug] %s states_slots=%s->%s bt_opens=%d/%d cam_opens=%d/%d failed16=%s last_bt=%s last_cam=%s' % (
      'PASS' if ok else 'FAIL', bc, ec, bt_ok, bt_rounds, cam_ok, cam_rounds, bad16,
      'yes' if last_bt else 'no', 'yes' if last_uvc else 'no'), flush=True)
q.cmd('quit')
for p, f in bt_procs + cam_procs:
    if p.poll() is None: p.terminate()
