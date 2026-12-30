import os, sys, hashlib, struct
img = sys.argv[1]
SS = 512
fd = os.open(img, os.O_RDONLY)
size = os.fstat(fd).st_size
# gpt entries
def rd(off, n): return os.pread(fd, n, off)
hdr = rd(512, 92)
ent_lba, nent, esz = struct.unpack_from('<QII', hdr, 72)
ents = []
raw = rd(ent_lba*SS, nent*esz)
for i in range(nent):
    e = raw[i*esz:(i+1)*esz]
    if e[:16] == b'\0'*16: continue
    s, l = struct.unpack_from('<QQ', e, 32)
    ents.append((i+1, s, l))
def data_ranges(lo, hi):
    pos = lo
    while pos < hi:
        try: d = os.lseek(fd, pos, os.SEEK_DATA)
        except OSError: return
        if d >= hi: return
        try: h = os.lseek(fd, d, os.SEEK_HOLE)
        except OSError: h = hi
        h = min(h, hi)
        yield d, h
        pos = h
out = {}
BLK = 1 << 20   # fixed grid so the hash does not depend on where the host file has holes
for n, s, l in ents:
    lo, hi = s*SS, (l+1)*SS
    h = hashlib.sha256(); nb = 0; seen = set()
    for d, e in data_ranges(lo, hi):
        b0 = (d - lo) // BLK; b1 = (e - 1 - lo) // BLK
        for bi in range(b0, b1 + 1):
            if bi in seen: continue
            seen.add(bi)
            off = lo + bi*BLK; c = min(BLK, hi - off)
            b = os.pread(fd, c, off)
            if b.count(0) == len(b):
                continue
            h.update(struct.pack('<Q', bi)); h.update(b); nb += len(b)
    print('p%d %12d..%12d data=%d sha256=%s' % (n, s, l, nb, h.hexdigest()))
# gpt copies + protective mbr
h1 = hashlib.sha256(rd(0, 34*SS)).hexdigest()
h2 = hashlib.sha256(rd(size - 33*SS, 33*SS)).hexdigest()
print('PRIMARY(lba0-33) sha256=' + h1)
print('BACKUP(last 33) sha256=' + h2)
print('gap-3429306368.. sha256=' + hashlib.sha256(b''.join(rd(3429306368*SS + o, 1<<20) for o in range(0, 64<<20, 1<<20))).hexdigest() + ' (first 64M of gap)')
