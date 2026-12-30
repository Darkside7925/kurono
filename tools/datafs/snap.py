#!/usr/bin/env python3
# snap.py SOCK OUT.png [delay_s] - QEMU monitor screendump to PNG (same recipe as
# tools/qemu-test/snap.py, parameterised for the datafs rigs' monitor socket).
import os
import socket
import sys
import time

sock_path = sys.argv[1]
out = sys.argv[2]
delay = float(sys.argv[3]) if len(sys.argv) > 3 else 0.0
if delay > 0:
    time.sleep(delay)
s = socket.socket(socket.AF_UNIX)
s.connect(sock_path)
s.settimeout(3)
try:
    s.recv(65536)
except Exception:
    pass
if os.path.exists(out):
    os.remove(out)
s.send(("screendump %s -f png\n" % out).encode())
time.sleep(2.0)
s.close()
for _ in range(40):
    if os.path.exists(out) and os.path.getsize(out) > 0:
        break
    time.sleep(0.1)
sys.exit(0 if os.path.exists(out) else 1)
