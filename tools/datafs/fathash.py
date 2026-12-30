#!/usr/bin/env python3
# fathash.py IMG@@OFFSET
# Print one sorted line per file on the FAT32 volume:
#   <::/path> <sha256> <bytes>
# Directories are skipped. Uses mtools (mdir -/ -a -b, mtype) so it works on
# a partition inside a disk image without mounting anything.
import hashlib
import subprocess
import sys

spec = sys.argv[1]
out = subprocess.check_output(["mdir", "-/", "-a", "-b", "-i", spec, "::"],
                              stderr=subprocess.DEVNULL).decode("latin1")
paths = sorted(p for p in out.splitlines()
               if p.startswith("::/") and not p.endswith("/"))
for p in paths:
    data = subprocess.check_output(["mtype", "-i", spec, p], stderr=subprocess.DEVNULL)
    print("%s %s %d" % (p, hashlib.sha256(data).hexdigest(), len(data)))
