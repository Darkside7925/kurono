#!/usr/bin/env python3
# qrel.py TAG dx dy [click]   relative mouse motion in small steps (usb-mouse), optional left click
import socket, json, sys, time
tag, dx, dy = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]); click = len(sys.argv) > 4
s = socket.socket(socket.AF_UNIX); s.connect('/mnt/sda4/kw/realhw/%s.qmp' % tag); s.settimeout(3)
f = s.makefile('rw'); f.readline()
def cmd(c, a=None):
    f.write(json.dumps({"execute": c, **({"arguments": a} if a else {})}) + "\n"); f.flush()
    while True:
        l = json.loads(f.readline())
        if 'return' in l or 'error' in l: return l
cmd('qmp_capabilities')
n = max(abs(dx), abs(dy)) // 20 + 1
for i in range(n):
    cmd('input-send-event', {"events": [{"type": "rel", "data": {"axis": "x", "value": dx // n}}, {"type": "rel", "data": {"axis": "y", "value": dy // n}}]})
    time.sleep(0.03)
if click:
    time.sleep(0.3)
    cmd('input-send-event', {"events": [{"type": "btn", "data": {"down": True, "button": "left"}}]}); time.sleep(0.12)
    cmd('input-send-event', {"events": [{"type": "btn", "data": {"down": False, "button": "left"}}]})
