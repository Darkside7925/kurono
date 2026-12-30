#!/usr/bin/env python3
# hashparts.py IMG [IDX...] - print every GPT entry (start/last/type/guid/name)
# and, for the listed partition indices (default: all), the sha256 of the
# partition's bytes. Used by install.sh to prove the other systems' partitions
# are byte-identical before/after an install.
import hashlib
import os
import struct
import sys

img = sys.argv[1]
want = set()
want_guids = set()
for a in sys.argv[2:]:
    if a.startswith("guid="):
        want_guids.add(a[5:])
    else:
        want.add(int(a))
SS = 512
fd = os.open(img, os.O_RDONLY)
size = os.fstat(fd).st_size


def rd(off, n):
    return os.pread(fd, n, off)


hdr = rd(SS, 92)
ent_lba, nent, esz = struct.unpack_from("<QII", hdr, 72)
raw = rd(ent_lba * SS, nent * esz)


def guid_text(b):
    return "%08x-%04x-%04x-%04x-%012x" % (
        struct.unpack("<I", b[0:4])[0],
        struct.unpack("<H", b[4:6])[0],
        struct.unpack("<H", b[6:8])[0],
        struct.unpack(">H", b[8:10])[0],
        int.from_bytes(b[10:16], "big"),
    )


for i in range(nent):
    e = raw[i * esz : (i + 1) * esz]
    if e[:16] == b"\0" * 16:
        continue
    s, l = struct.unpack_from("<QQ", e, 32)
    typ = guid_text(e[:16])
    uniq = guid_text(e[16:32])
    name = e[56:128].decode("utf-16-le", "replace").split("\0")[0]
    idx = i + 1
    h = "-"
    if (not want and not want_guids) or idx in want or uniq in want_guids:
        d = hashlib.sha256()
        pos = s * SS
        end = (l + 1) * SS
        while pos < end:
            c = min(1 << 20, end - pos)
            d.update(rd(pos, c))
            pos += c
        h = d.hexdigest()
    print("p%d start=%d last=%d type=%s guid=%s name=%s sha256=%s" % (idx, s, l, typ, uniq, name, h))
