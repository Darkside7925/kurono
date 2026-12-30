#!/usr/bin/env python3
# drive.py - input and screendump helpers for the gpt repair qemu rig
#   drive.py snap MON OUT.png
#   drive.py click QMP W H x y [x y ...]
#   drive.py key QMP key [key ...]
#   drive.py keyrep QMP COUNT key
import json, os, socket, sys, time

def qmp_connect(path):
    s = socket.socket(socket.AF_UNIX)
    s.connect(path)
    s.settimeout(5)
    f = s.makefile('rw')
    f.readline()
    f.write(json.dumps({"execute": "qmp_capabilities"}) + "\n"); f.flush()
    while True:
        l = json.loads(f.readline())
        if 'return' in l or 'error' in l: break
    return s, f

def qmp_cmd(f, c, a=None):
    f.write(json.dumps({"execute": c, **({"arguments": a} if a else {})}) + "\n"); f.flush()
    while True:
        l = json.loads(f.readline())
        if 'return' in l or 'error' in l: return l

def snap(mon, out):
    s = socket.socket(socket.AF_UNIX)
    s.connect(mon); s.settimeout(3)
    try: s.recv(65536)
    except Exception: pass
    if os.path.exists(out): os.remove(out)
    s.send(("screendump %s -f png\n" % out).encode())
    time.sleep(1.5)
    s.close()
    for _ in range(40):
        if os.path.exists(out) and os.path.getsize(out) > 0: return 0
        time.sleep(0.1)
    return 1

def click(qmp, w, h, pts):
    s, f = qmp_connect(qmp)
    for i in range(0, len(pts), 2):
        x = int(pts[i]) * 32767 // max(w - 1, 1)
        y = int(pts[i + 1]) * 32767 // max(h - 1, 1)
        qmp_cmd(f, "input-send-event", {"events": [{"type": "abs", "data": {"axis": "x", "value": x}}, {"type": "abs", "data": {"axis": "y", "value": y}}]})
        time.sleep(0.25)
        qmp_cmd(f, "input-send-event", {"events": [{"type": "btn", "data": {"down": True, "button": "left"}}]})
        time.sleep(0.12)
        qmp_cmd(f, "input-send-event", {"events": [{"type": "btn", "data": {"down": False, "button": "left"}}]})
        time.sleep(0.7)
    s.close()

def key(qmp, keys, delay=0.45):
    s, f = qmp_connect(qmp)
    for k in keys:
        qmp_cmd(f, "send-key", {"keys": [{"type": "qcode", "data": k}]})
        time.sleep(delay)
    s.close()

if __name__ == "__main__":
    a = sys.argv[1:]
    if not a: sys.exit(2)
    if a[0] == "snap": sys.exit(snap(a[1], a[2]))
    if a[0] == "quit":
        s, f = qmp_connect(a[1]); qmp_cmd(f, "quit"); s.close()
    elif a[0] == "click": click(a[1], int(a[2]), int(a[3]), a[4:])
    elif a[0] == "key": key(a[1], a[2:])
    elif a[0] == "keyrep": key(a[1], [a[3]] * int(a[2]), 0.12)
    else: sys.exit(2)
