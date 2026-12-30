#!/bin/bash
# snap.sh TAG out.png [device]   (monitor screendump, png; device = display device id for multi-head)
W=/mnt/sda4/kw/realhw
TAG=$1; OUT=$2; DEV=${3:-}
python3 -I - "$W/$TAG.mon" "$OUT" "$DEV" <<'PY'
import socket, sys, time, os
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.settimeout(3)
try: s.recv(4096)
except Exception: pass
if os.path.exists(sys.argv[2]): os.remove(sys.argv[2])
cmd = "screendump %s -f png %s" % (sys.argv[2], sys.argv[3])
s.send((cmd.strip() + "\n").encode()); time.sleep(1.2)
PY
