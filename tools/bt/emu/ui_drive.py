#!/usr/bin/env python3
# ui_drive.py LOG MON QMP TAG  - clicks through Settings > Bluetooth.
import json, os, re, socket, sys, time
from PIL import Image

logf, mon, qmp, tag = sys.argv[1:5]
outdir = "$HOME/kw/runs"

def waitlog(pat, start=0, timeout=60):
    end = time.time() + timeout
    while time.time() < end:
        try:
            d = open(logf, 'rb').read()
        except FileNotFoundError:
            d = b''
        m = re.search(pat.encode(), d[start:])
        if m:
            return start + m.start()
        time.sleep(0.2)
    raise RuntimeError("log timeout: " + pat)

def shot(n):
    p = os.path.join(outdir, "ui-%s-%d.png" % (tag, n))
    s = socket.socket(socket.AF_UNIX)
    s.connect(mon); s.settimeout(3); time.sleep(0.2)
    try: s.recv(65536)
    except Exception: pass
    ppm = "/tmp/ui_%s_%d.ppm" % (tag, n)
    s.send(("screendump %s\n" % ppm).encode()); time.sleep(1.2)
    try: s.recv(65536)
    except Exception: pass
    s.close()
    Image.open(ppm).convert('RGB').save(p)
    print("[ui] shot", p)

class Q:
    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX)
        self.s.connect(path); self.s.settimeout(5)
        self.f = self.s.makefile('rw'); self.f.readline()
        self.cmd('qmp_capabilities')
    def cmd(self, c, a=None):
        self.f.write(json.dumps({"execute": c, **({"arguments": a} if a else {})}) + "\n"); self.f.flush()
        while True:
            l = json.loads(self.f.readline())
            if 'return' in l or 'error' in l: return l
    def move(self, x, y):
        self.cmd('input-send-event', {"events": [
            {"type": "abs", "data": {"axis": "x", "value": x * 32767 // 1023}},
            {"type": "abs", "data": {"axis": "y", "value": y * 32767 // 767}}]})
        time.sleep(0.2)
    def click(self, x, y):
        self.cmd('input-send-event', {"events": [
            {"type": "abs", "data": {"axis": "x", "value": x * 32767 // 1023}},
            {"type": "abs", "data": {"axis": "y", "value": y * 32767 // 767}}]})
        time.sleep(0.2)
        self.cmd('input-send-event', {"events": [{"type": "btn", "data": {"down": True, "button": "left"}}]})
        time.sleep(0.1)
        self.cmd('input-send-event', {"events": [{"type": "btn", "data": {"down": False, "button": "left"}}]})
        time.sleep(0.4)
    def type(self, text):
        for ch in text:
            self.cmd('send-key', {"keys": [{"type": "qcode", "data": ch}]})
            time.sleep(0.15)

def main():
    # wait for the VMs monitor and initial power-on
    end = time.time() + 360
    while time.time() < end:
        if os.path.exists(mon) and os.path.exists(qmp):
            try:
                if b'[bt] powered 1' in open(logf, 'rb').read(): break
            except Exception: pass
        time.sleep(0.3)
    else:
        raise RuntimeError("no monitor/powered")
    time.sleep(5)
    q = Q(qmp)
    shot(0)
    q.click(930, 365); waitlog(r'\[bt\] found '); time.sleep(0.8); shot(1)
    q.click(917, 478); waitlog(r'\[bt\] pin-ask '); time.sleep(0.8); shot(2)
    q.click(793, 532); time.sleep(0.5); q.type("0000"); time.sleep(0.5); shot(3)
    q.click(921, 582); waitlog(r'\[bt\] paired '); time.sleep(0.6)
    q.click(910, 478); waitlog(r'\[bt\] connected '); time.sleep(0.5); shot(4); shot(5)
    q.click(916, 537); waitlog(r'\[bt\] forgotten '); time.sleep(0.8); shot(6)
    off = len(open(logf, 'rb').read())
    q.click(928, 188); waitlog(r'\[bt\] powered 0', off); time.sleep(2.0)
    q.click(500, 650); time.sleep(1.5); shot(7)
    on = len(open(logf, 'rb').read())
    q.click(928, 188)
    try:
        waitlog(r'\[bt\] powered 1', on, timeout=10)
    except Exception:
        q.click(928, 188)
        waitlog(r'\[bt\] powered 1', on, timeout=15)
    time.sleep(2.0); q.click(500, 650); time.sleep(1.5); shot(8)
    print("[ui] PASS scan pair pin connect forget off on")

try:
    main()
except Exception as e:
    print("[ui] FAIL", e)
    sys.exit(1)
