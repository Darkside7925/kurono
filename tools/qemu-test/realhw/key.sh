#!/bin/bash
# key.sh TAG key...   monitor sendkey
python3 -I - "/mnt/sda4/kw/realhw/$1.mon" "${@:2}" <<'PY'
import socket, sys, time
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.settimeout(2)
try: s.recv(4096)
except Exception: pass
for k in sys.argv[2:]:
    s.send(("sendkey %s\n" % k).encode()); time.sleep(0.5)
PY
