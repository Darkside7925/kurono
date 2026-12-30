#!/usr/bin/env python3
# setupcut.py - host side of setupcut.sh: pick cut points in a qemu blklogwrites log of a
# setup install, rebuild the disk after a cut there, and check the GPT copies.
import sys, os, struct, zlib, random, subprocess, shutil, mmap, hashlib

MAGIC = 0x6a736677736872
DISCARD = 4

def parse(logf):
    f = open(logf, 'rb')
    size = os.path.getsize(logf)
    m = mmap.mmap(f.fileno(), size, access=mmap.ACCESS_READ)
    magic, ver, nr, ss = struct.unpack_from('<QQQI', m, 0)
    if magic != MAGIC:
        raise SystemExit('setupcut: bad blklogwrites log')
    p = ss
    ents = []
    while p + ss <= size:
        sec, cnt, fl, dl = struct.unpack_from('<QQQQ', m, p)
        if not (sec or cnt or fl or dl):
            break
        p += ss
        if fl & DISCARD:
            ents.append((sec, cnt, fl, None))
            continue
        ents.append((sec, cnt, fl, p))
        p += (cnt * 512 + ss - 1) // ss * ss
    return m, ents

def pick(logf, disk, n, seed):
    m, ents = parse(logf)
    total = os.path.getsize(disk) // 512
    writes = [i for i, e in enumerate(ents) if e[3] is not None and e[1] > 0]
    if not writes:
        raise SystemExit('setupcut: no disk writes in the log')
    last = writes[-1]
    gpt_lo, gpt_hi = 33, total - 34
    tab = []
    for i in writes:
        s, c = ents[i][0], ents[i][1]
        if s <= gpt_lo or s + c - 1 >= gpt_hi:
            tab.append(i)
    r = random.Random(seed)
    hi = max(0, last - 1)
    cand = set()
    near = n // 2
    if tab:
        pool = []
        for t in tab:
            for d in (-2, -1, 0, 1, 2):
                p = t + d
                if 0 <= p <= hi:
                    pool.append(p)
        pool = sorted(set(pool))
        r.shuffle(pool)
        for p in pool[:near]:
            cand.add(p)
    while len(cand) < n:
        if len(cand) % 3 == 0:
            cand.add(r.randint(0, hi))
        else:
            q = r.randint(0, max(1, hi - 1))
            cand.add(q)
    out = sorted(cand)[:n]
    print(f'setupcut: {len(ents)} log entries, {len(writes)} writes, table writes at {tab[:8]}', file=sys.stderr)
    for p in out:
        print(p)

def pickflush(logf, disk, nrand, seed):
    m, ents = parse(logf)
    total = os.path.getsize(disk) // 512
    writes = [i for i, e in enumerate(ents) if e[3] is not None and e[1] > 0]
    flushes = [i for i, e in enumerate(ents) if (e[2] & 1) and e[1] == 0]
    if not writes:
        raise SystemExit('setupcut: no disk writes in the log')
    last = writes[-1]
    allflush = [i for i in flushes if i <= last]
    cand = set(allflush)
    r = random.Random(seed)
    lo = min(allflush) if allflush else 0
    hi = max(allflush) if len(allflush) > 1 else last
    between = [i for i in writes if i not in cand and lo < i < hi]
    if len(between) < nrand:
        between = [i for i in writes if i not in cand]
    r.shuffle(between)
    for i in between[:nrand]:
        cand.add(i)
    # each write of a table copy: the states between the two copies
    tab = [i for i in writes if ents[i][0] <= 33 or ents[i][0] + ents[i][1] - 1 >= total - 34]
    cand.update(tab)
    out = sorted(cand)
    print(f'setupcut: table writes at {tab}', file=sys.stderr)
    print(f'setupcut: {len(ents)} log entries, {len(writes)} writes, {len(allflush)} flush points, {len(out)} cuts ({len(allflush)} flush + {len(out)-len(allflush)} random)', file=sys.stderr)
    for p in out:
        print(p)

def apply(base, logf, idx, out):
    subprocess.run(['cp', '--sparse=always', base, out], check=True)
    m, ents = parse(logf)
    n = 0
    with open(out, 'r+b', buffering=0) as f:
        for i in range(0, idx + 1):
            sec, cnt, fl, p = ents[i]
            if p is None or cnt == 0:
                continue
            f.seek(sec * 512)
            f.write(m[p:p + cnt * 512])
            n += 1
    print(f'setupcut: state at entry {idx}: {n} writes applied')

def gpt_copy_ok(hdr, img, total, backup):
    if hdr[:8] != b'EFI PART' or len(hdr) < 92:
        return False
    rev, hsize, hcrc = struct.unpack_from('<III', hdr, 8)
    cur, bak, fu, lu = struct.unpack_from('<QQQQ', hdr, 24)
    elba, nent, esz, ecrc = struct.unpack_from('<QIII', hdr, 72)
    if hsize < 92 or hsize > len(hdr) or rev != 0x10000:
        return False
    h = bytearray(hdr[:hsize]); h[16:20] = b'\0\0\0\0'
    if zlib.crc32(h) & 0xffffffff != hcrc:
        return False
    if backup:
        if cur != total - 1 or bak != 1:
            return False
    else:
        if cur != 1 or bak <= 1 or bak >= total:
            return False
    if not nent or nent > 128 or esz != 128 or fu < 2 or lu < fu or lu >= total:
        return False
    eb = nent * esz
    if elba < 1 or elba * 512 + eb > os.path.getsize(img):
        return False
    with open(img, 'rb') as f:
        f.seek(elba * 512)
        ent = f.read(eb)
    if len(ent) != eb:
        return False
    return (zlib.crc32(ent) & 0xffffffff) == ecrc

def gptcheck(img):
    total = os.path.getsize(img) // 512
    with open(img, 'rb') as f:
        f.seek(512)
        pri = f.read(512)
        f.seek((total - 1) * 512)
        bak = f.read(512)
    p = gpt_copy_ok(pri, img, total, False)
    b = gpt_copy_ok(bak, img, total, True)
    print(f'setupcut: gpt primary={"ok" if p else "bad"} backup={"ok" if b else "bad"}')
    return 0 if (p or b) else 1

def guid_text(b):
    return "%08x-%04x-%04x-%04x-%012x" % (
        struct.unpack('<I', b[0:4])[0], struct.unpack('<H', b[4:6])[0],
        struct.unpack('<H', b[6:8])[0], struct.unpack('>H', b[8:10])[0],
        int.from_bytes(b[10:16], 'big'))

def gpt_entries(img):
    total = os.path.getsize(img) // 512
    with open(img, 'rb') as f:
        f.seek(512); pri = f.read(512)
        f.seek((total - 1) * 512); bak = f.read(512)
    hdr = pri if gpt_copy_ok(pri, img, total, False) else (bak if gpt_copy_ok(bak, img, total, True) else None)
    if not hdr:
        return None
    elba, nent, esz = struct.unpack_from('<QII', hdr, 72)
    with open(img, 'rb') as f:
        f.seek(elba * 512); raw = f.read(nent * esz)
    out = {}
    for i in range(nent):
        e = raw[i * esz:(i + 1) * esz]
        if e[:16] == b'\0' * 16: continue
        first, last = struct.unpack_from('<QQ', e, 32)
        name = e[56:128].decode('utf-16-le', 'replace').split('\0')[0]
        out[i + 1] = (first, last, guid_text(e[:16]), guid_text(e[16:32]), name)
    return out

def part_hash(img, first, last):
    fd = os.open(img, os.O_RDONLY)
    lo, hi = first * 512, (last + 1) * 512
    BLK = 1 << 20
    h = hashlib.sha256(); seen = set(); pos = lo
    try:
        while pos < hi:
            try: d = os.lseek(fd, pos, os.SEEK_DATA)
            except OSError: break
            if d >= hi: break
            try: e = os.lseek(fd, d, os.SEEK_HOLE)
            except OSError: e = hi
            if e > hi: e = hi
            b0 = (d - lo) // BLK; b1 = (e - 1 - lo) // BLK
            for bi in range(b0, b1 + 1):
                if bi in seen: continue
                seen.add(bi)
                off = lo + bi * BLK; n = min(BLK, hi - off)
                b = os.pread(fd, n, off)
                if b.count(0) == len(b): continue
                h.update(struct.pack('<Q', bi)); h.update(b)
            pos = e
    finally:
        os.close(fd)
    return h.hexdigest()

def others(img):
    E = gpt_entries(img)
    if E is None:
        print('setupcut: no valid gpt copy')
        return 1
    for n in (1, 2, 3, 4, 6, 7, 8, 9):
        if n not in E:
            print('setupcut: p%d missing' % n); return 1
        first, last, typ, guid, name = E[n]
        print('p%d first=%d last=%d type=%s guid=%s name=%s sha256=%s' %
              (n, first, last, typ, guid, name, part_hash(img, first, last)))
    return 0

a = sys.argv
if a[1] == 'pick':
    pick(a[2], a[3], int(a[4]), int(a[5]))
elif a[1] == 'pickflush':
    pickflush(a[2], a[3], int(a[4]), int(a[5]))
elif a[1] == 'apply':
    apply(a[2], a[3], int(a[4]), a[5])
elif a[1] == 'gptcheck':
    sys.exit(gptcheck(a[2]))
elif a[1] == 'others':
    sys.exit(others(a[2]))
else:
    raise SystemExit('usage: pick|apply|gptcheck')
