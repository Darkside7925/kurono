#!/usr/bin/env python3
# hashimg.py IMG - sha256 over the image's logical content (size + every nonzero 1 MiB block)
import hashlib, os, struct, sys
p = sys.argv[1]
fd = os.open(p, os.O_RDONLY)
sz = os.fstat(fd).st_size
h = hashlib.sha256(); h.update(struct.pack('<Q', sz))
BLK = 1 << 20
seen = set()
pos = 0
while pos < sz:
    try: d = os.lseek(fd, pos, os.SEEK_DATA)
    except OSError: break
    try: e = os.lseek(fd, d, os.SEEK_HOLE)
    except OSError: e = sz
    e = min(e, sz)
    for bi in range(d // BLK, (e - 1) // BLK + 1):
        if bi in seen: continue
        seen.add(bi)
        off = bi * BLK
        b = os.pread(fd, min(BLK, sz - off), off)
        if b.count(0) != len(b):
            h.update(struct.pack('<Q', bi)); h.update(b)
    pos = e
print(h.hexdigest())
