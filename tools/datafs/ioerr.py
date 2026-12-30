#!/usr/bin/env python3
"""ioerr.py SOCK add|clear [JSON rules] - make the disk node nv0 of a running qemu fail (blkdebug), or
stop failing. A rule is an inject-error of blkdebug, e.g. {"iotype":"write","errno":5}."""
import json, socket, sys
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); f = s.makefile("rw")
def cmd(c, **a):
    f.write(json.dumps({"execute": c, "arguments": a} if a else {"execute": c}) + "\n"); f.flush()
    while True:
        r = json.loads(f.readline())
        if "return" in r or "error" in r: break
    if "error" in r: print(c, r["error"]["desc"]); sys.exit(1)
f.readline(); cmd("qmp_capabilities")
if sys.argv[2] == "add":
    rules = [dict({"event": "none", "immediately": True}, **x) for x in json.loads(sys.argv[3])]
    cmd("blockdev-add", driver="blkdebug", **{"node-name": "bad", "image": "d0", "inject-error": rules})
    cmd("blockdev-reopen", options=[{"driver": "raw", "node-name": "nv0", "file": "bad"}])
else:
    cmd("blockdev-reopen", options=[{"driver": "raw", "node-name": "nv0", "file": "d0"}]); cmd("blockdev-del", **{"node-name": "bad"})
print("ok", sys.argv[2])
