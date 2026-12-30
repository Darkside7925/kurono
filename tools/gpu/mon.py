#!/usr/bin/env python3
# mon.py SOCK "monitor command"... - send commands to a qemu monitor socket.
import socket, sys, time
s = socket.socket(socket.AF_UNIX); s.settimeout(3); s.connect(sys.argv[1])
def rd():
    b = b""
    try:
        while not b.endswith(b"(qemu) "):
            d = s.recv(65536)
            if not d: break
            b += d
    except OSError: pass
    return b
rd()
for c in sys.argv[2:]:
    s.sendall(c.encode() + b"\n")
    if c == "quit": break
    out = rd().decode("latin1").replace("(qemu) ", "")
    print("\n".join(l for l in out.splitlines()[1:] if l.strip()))
