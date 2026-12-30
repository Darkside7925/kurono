#!/usr/bin/env python3
# qclick.py TAG W H  x y [x y ...]   abs tablet clicks in desktop pixels (W x H = the desktop size the tablet spans)
import socket, json, sys, time
tag, W, H = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
pts = [int(v) for v in sys.argv[4:]]
s = socket.socket(socket.AF_UNIX); s.connect('/mnt/sda4/kw/realhw/%s.qmp' % tag); s.settimeout(3)
f = s.makefile('rw')
f.readline()
def cmd(c, a=None):
    f.write(json.dumps({"execute": c, **({"arguments": a} if a else {})}) + "\n"); f.flush()
    while True:
        l = json.loads(f.readline())
        if 'return' in l or 'error' in l: return l
cmd('qmp_capabilities')
def ev(evs): return cmd('input-send-event', {"events": evs})
for i in range(0, len(pts), 2):
    x = pts[i] * 32767 // max(W - 1, 1); y = pts[i+1] * 32767 // max(H - 1, 1)
    ev([{"type": "abs", "data": {"axis": "x", "value": x}}, {"type": "abs", "data": {"axis": "y", "value": y}}])
    time.sleep(0.25)
    ev([{"type": "btn", "data": {"down": True, "button": "left"}}]); time.sleep(0.12)
    ev([{"type": "btn", "data": {"down": False, "button": "left"}}]); time.sleep(0.6)
