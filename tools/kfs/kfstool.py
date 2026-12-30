#!/usr/bin/env python3
"""kfstool.py: the store of a Kurono partition, KURONO.KFS, seen from Linux or WSL (Windows: make-kfs.ps1).

  kfstool.py make  ROOT [--mb N] [--leave MB]   make an empty store in the root of a mounted FAT32 volume
  kfstool.py check ROOT_OR_FILE                 is it usable, and is everything inside it whole
  kfstool.py list  ROOT_OR_FILE [PREFIX]        what is saved in it
  kfstool.py get   ROOT_OR_FILE /path OUT       copy one saved file out

ROOT is a drive (E:\\) or a mount point. `make` works through normal file calls only: no raw
device, no admin rights, nothing but its own new file is written.

What Kurono asks of the file (drivers/disklog.cpp find_root_file, fs/persist.cpp, fs/kfs.cpp):
  - named KURONO.KFS in the root of the one FAT32 volume labelled KURONO
  - one contiguous run of clusters, or it is not used at all ("KURONO.KFS is fragmented")
  - at least 256 KB, below 4 GiB (FAT32); a part of a cluster at the end is not used
  - no format from outside: the first block must not be an old store, zeros are what a new one
    looks like. the first start finds no volume in it, starts with the default files, and the first
    save writes the volume.
"""
import os, sys, struct, zlib, argparse, time

NAME, TMP = 'KURONO.KFS', 'KFSNEW.TMP'
BLK, MAGIC = 4096, 0x4B465332
MAX_MB, MIN_MB = 4095, 64
WIN = os.name == 'nt'

class Bad(Exception): pass

if WIN:
    import ctypes
    from ctypes import wintypes as W
    K = ctypes.WinDLL('kernel32', use_last_error=True)
    K.CreateFileW.restype = W.HANDLE
    K.CreateFileW.argtypes = [W.LPCWSTR, W.DWORD, W.DWORD, W.LPVOID, W.DWORD, W.DWORD, W.HANDLE]
    K.DeviceIoControl.argtypes = [W.HANDLE, W.DWORD, W.LPVOID, W.DWORD, W.LPVOID, W.DWORD, ctypes.POINTER(W.DWORD), W.LPVOID]
    K.CloseHandle.argtypes = [W.HANDLE]
    K.GetVolumeInformationW.argtypes = [W.LPCWSTR, W.LPWSTR, W.DWORD, W.LPVOID, W.LPVOID, W.LPVOID, W.LPWSTR, W.DWORD]

def volume(root):
    """(file system, label, cluster bytes, free bytes)"""
    if WIN:
        r = os.path.splitdrive(os.path.abspath(root))[0] + '\\'
        lab, fs = ctypes.create_unicode_buffer(64), ctypes.create_unicode_buffer(64)
        if not K.GetVolumeInformationW(r, lab, 64, None, None, None, fs, 64): raise Bad('cannot read the volume of ' + root)
        a, b, c, d = (W.DWORD() for _ in range(4))
        K.GetDiskFreeSpaceW(r, *map(ctypes.byref, (a, b, c, d)))
        return fs.value, lab.value, a.value * b.value, a.value * b.value * c.value
    best = ('', '', '')
    for l in open('/proc/self/mounts'):
        dev, mp, fs = l.split()[:3]
        mp = mp.replace('\\040', ' ')
        if os.path.realpath(root) == mp or (os.path.realpath(root) + '/').startswith(mp.rstrip('/') + '/'):
            if len(mp) >= len(best[1]): best = (dev, mp, fs)
    st = os.statvfs(root); lab = ''
    import subprocess                                               # the label in the root directory, as Kurono reads it too
    lab = subprocess.run(['blkid', '-p', '-o', 'value', '-s', 'LABEL', best[0]], capture_output=True, text=True).stdout.strip()
    return ('FAT32' if best[2] in ('vfat', 'msdos') else best[2]), lab, st.f_bsize, st.f_bfree * st.f_bsize

def runs(path, size, clus):
    """[(first cluster, clusters)], in file order, neighbours joined"""
    out = []
    def add(lcn, n):
        if out and out[-1][0] + out[-1][1] == lcn: out[-1][1] += n
        else: out.append([lcn, n])
    if WIN:
        h = K.CreateFileW(path, 0x80, 7, None, 3, 0, None)          # FILE_READ_ATTRIBUTES
        if h in (None, W.HANDLE(-1).value): raise Bad('cannot open %s: %d' % (path, ctypes.get_last_error()))
        try:
            vcn, buf, got = 0, ctypes.create_string_buffer(65536), W.DWORD()
            while True:
                q = ctypes.create_string_buffer(struct.pack('<q', vcn), 8)
                ok = K.DeviceIoControl(h, 0x00090073, q, 8, buf, 65536, ctypes.byref(got), None)
                e = ctypes.get_last_error()
                if not ok and e == 38: break                         # at the end
                if not ok and e != 234: raise Bad('FSCTL_GET_RETRIEVAL_POINTERS: error %d' % e)
                n, start = struct.unpack_from('<Ixxxxq', buf, 0)
                for i in range(n):
                    nxt, lcn = struct.unpack_from('<qq', buf, 16 + 16 * i)
                    if lcn < 0: raise Bad('the file has holes')
                    add(lcn, nxt - start); start = nxt
                vcn = start
                if ok: break
        finally: K.CloseHandle(h)
        return out
    import fcntl, array
    with open(path, 'rb') as f:
        a = array.array('i', [0]); fcntl.ioctl(f, 2, a); bsz = a[0]  # FIGETBSZ
        step = max(1, clus // bsz)
        for i in range((size + clus - 1) // clus):
            a = array.array('i', [i * step]); fcntl.ioctl(f, 1, a)   # FIBMAP
            if a[0] == 0: raise Bad('the file has holes')
            add(a[0] // step, 1)
    return out

# make
def make(a):
    fs, lab, clus, free = volume(a.root)
    if fs != 'FAT32' and not a.any_fs: raise Bad('%s is %s, not FAT32' % (a.root, fs or 'unknown'))
    if not a.any_fs and lab.upper() != 'KURONO': raise Bad('the volume is labelled "%s", not KURONO' % lab)
    have = {n.upper(): n for n in os.listdir(a.root)}
    if NAME in have: raise Bad('%s is there already, nothing was changed' % NAME)
    for n, why in (('KURONO.OLD', 'an older store waits there'), ('DATAFS.CFG', 'this install keeps its files on a KURONO-DATA partition'),
                   ('KBRESTOR.JNL', 'a restore from a backup was cut short; start Kurono once first')):
        if n in have: raise Bad('%s exists: %s' % (n, why))
    if TMP in have: raise Bad('%s is left from an earlier try: delete it first' % TMP)
    room = (free >> 20) - a.leave
    mb = a.mb or min(MAX_MB, room)
    if mb > MAX_MB: raise Bad('at most %d MB (a FAT32 file ends below 4 GiB)' % MAX_MB)
    if mb < MIN_MB or mb > room: raise Bad('%d MB free, %d MB stay free, %d MB asked: too little room' % (free >> 20, a.leave, mb))
    tmp, dst = os.path.join(a.root, TMP), os.path.join(a.root, NAME)
    t0 = time.time()
    for turn in range(3):
        size = mb << 20
        fd = os.open(tmp, os.O_RDWR | os.O_CREAT | os.O_EXCL | getattr(os, 'O_BINARY', 0))
        try:
            if WIN: os.ftruncate(fd, size)
            else: os.posix_fallocate(fd, 0, size)
            os.fsync(fd)
            r = runs(tmp, size, clus)
            if len(r) == 1:
                z = bytes(4 << 20); os.lseek(fd, 0, 0)
                for off in range(0, size, len(z)): os.write(fd, z[:min(len(z), size - off)])
                os.fsync(fd)
        except BaseException:
            os.close(fd); os.unlink(tmp); raise
        os.close(fd)
        if len(r) == 1: break
        big = max(n for _, n in r) * clus >> 20
        os.unlink(tmp)
        print('%d MB came out in %d pieces, the biggest %d MB' % (mb, len(r), big))
        if a.mb or big < MIN_MB: raise Bad('no contiguous room for %d MB: free or defragment some space, or ask for %d' % (mb, big))
        mb = big
    else: raise Bad('no contiguous room was given in three tries')
    r = runs(tmp, size, clus)                                       # after the fill, as Kurono will see it
    with open(tmp, 'rb') as f:
        for off in range(0, size, max(4 << 20, size // 64 >> 20 << 20)):
            f.seek(off); b = f.read(1 << 20)
            if b.count(0) != len(b) or not b: os.unlink(tmp); raise Bad('the zeros did not read back at %d' % off)
    if len(r) != 1 or os.path.getsize(tmp) != size: os.unlink(tmp); raise Bad('the finished file is not one run')
    os.rename(tmp, dst)
    if not WIN: os.sync()
    print('made %s: %d MB, one run of %d clusters of %d bytes, empty, in %.1f s' % (dst, mb, r[0][1], clus, time.time() - t0))
    return check(argparse.Namespace(what=a.root, quiet=False, any_fs=a.any_fs))

class Kfs:
    def __init__(self, f, size, base=0):
        self.f, self.base, self.n = f, base, size // BLK
        b = self.rd(0, 1)
        self.empty = b.count(0) == BLK
        s = struct.unpack_from('<17I', b)
        self.magic, self.ver, bs, self.total, self.ni, self.bm, self.bmb, self.it, self.itb, self.data, self.free, isz, self.gen = s[:13]
        self.ok = self.magic == MAGIC and s[16] == zlib.crc32(b[:64]) and bs == BLK and isz == 256
        self.err = []
        if self.ok and self.total > self.n: self.ok = False; self.err.append('volume larger than the file')
        if self.ok: self.itab = self.rd(self.it, self.itb); self.bits = self.rd(self.bm, self.bmb)
    def rd(self, b, n):
        self.f.seek(self.base + b * BLK); d = self.f.read(n * BLK)
        if len(d) != n * BLK: raise Bad('short read at block %d' % b)
        return d
    def inode(self, i):
        d = self.itab[i * 256:i * 256 + 256]
        t, mode, uid, gid, _, fl, size, _, mt, _, _, blocks, ec, ov = struct.unpack_from('<IHHHHHQIIIIIII', d)
        return dict(t=t, mode=mode, uid=uid, gid=gid, fl=fl, size=size, mt=mt, blocks=blocks, ec=ec, ov=ov, raw=d[72:])
    def extents(self, n, own=None):
        ex = [struct.unpack_from('<II', n['raw'], 8 * i) for i in range(min(n['ec'], 23))]
        c = n['ov'] if n['ec'] > 23 else 0
        seen = 0
        while c:
            if own is not None: own.append((c, 1))
            b = self.rd(c, 1); nx, k = struct.unpack_from('<II', b)
            ex += [struct.unpack_from('<II', b, 8 + 8 * i) for i in range(k)]
            c = nx; seen += 1
            if seen > 100000: raise Bad('overflow chain loops')
        return ex
    def data_of(self, n):
        if n['fl'] & 1 or n['size'] == 0: yield n['raw'][:n['size']]; return
        left = n['size']
        for s, l in self.extents(n):
            while l and left:
                k = min(l, 1024); d = self.rd(s, k)[:left]; yield d; left -= len(d); s += k; l -= k
    def entries(self, n):
        d = b''.join(self.rd(s, l) for s, l in self.extents(n))[:n['size']]
        for b in range(0, len(d), BLK):
            j = 0
            while j < 64:
                i, nl, _ = struct.unpack_from('<IHH', d, b + 64 * j)
                if i in (0, 0xFFFFFFFF): j += 1; continue
                k = 1 if nl <= 55 else (nl + 55) // 56
                yield b''.join(d[b + 64 * (j + x) + 8:b + 64 * (j + x) + 64] for x in range(k))[:nl].decode('utf-8', 'surrogateescape'), i
                j += k
    def walk(self, i=1, path='', seen=None):
        seen = set() if seen is None else seen
        if i in seen or i >= self.ni: self.err.append('%s: inode %d used twice or out of range' % (path, i)); return
        seen.add(i); n = self.inode(i); yield path or '/', i, n
        if n['t'] == 2:
            for name, c in self.entries(n): yield from self.walk(c, path + '/' + name, seen)
    def verify(self, read_all=False):
        used = {}
        def take(s, l, who):
            if s < 1 or s + l > self.total: self.err.append('%s: extent %d+%d outside' % (who, s, l)); return
            for b in range(s, s + l):
                if b in used: self.err.append('block %d belongs to %s and %s' % (b, used[b], who)); return
                used[b] = who
        take(self.bm, self.bmb, 'bitmap'); take(self.it, self.itb, 'inodes')
        files = byts = 0
        for p, i, n in self.walk():
            if n['t'] not in (1, 2, 3): self.err.append('%s: type %d' % (p, n['t'])); continue
            files += n['t'] == 1; byts += n['size'] if n['t'] == 1 else 0
            if n['fl'] & 1:
                if n['size'] > 184: self.err.append(p + ': inline size')
                continue
            own = []; ex = self.extents(n, own)
            if len(ex) != n['ec']: self.err.append(p + ': extent count')
            if sum(l for _, l in ex) * BLK < n['size']: self.err.append(p + ': size without blocks')
            for s, l in ex + own: take(s, l, p)
            if read_all and n['t'] != 2:
                if sum(map(len, self.data_of(n))) != n['size']: self.err.append(p + ': short')
        for b in used:
            if not self.bits[b >> 3] >> (b & 7) & 1: self.err.append('block %d of %s is marked free' % (b, used[b])); break
        nset = sum(bin(x).count('1') for x in self.bits)
        self.leak = nset - len(used) - 1
        return files, byts, len(used)

def openk(what):
    p = os.path.join(what, NAME) if os.path.isdir(what) else what
    if not os.path.exists(p): raise Bad('no %s' % p)
    f = open(p, 'rb'); return p, f, Kfs(f, os.path.getsize(p))

def check(a):
    p, f, k = openk(a.what); size = os.path.getsize(p); good = True
    if os.path.isdir(a.what):
        fs, lab, clus, free = volume(a.what); r = runs(p, size, clus)
        good = len(r) == 1 and (a.any_fs or fs == 'FAT32')
        print('%s: %.1f MB on %s "%s", %s, %d MB free beside it' % (p, size / 1048576, fs, lab, 'one run: usable' if len(r) == 1 else '%d PIECES: Kurono will not use it' % len(r), free >> 20))
    if k.empty: print('empty: the first start of Kurono begins with it, the first save fills it'); return good
    if k.magic != MAGIC: print('NOT a store and not zeros: Kurono takes it as empty and writes over it'); return good
    if not k.ok: print('DAMAGED superblock', k.err); return False
    files, byts, used = k.verify()
    print('volume v%d, save number %d, %d files, %.1f MB, %.1f of %.1f MB in use' % (k.ver, k.gen, files, byts / 1048576, used / 256, k.total / 256))
    for e in k.err[:10]: print('ERROR', e)
    if k.leak: print('note: %d blocks marked used that nothing owns' % k.leak)
    print('WHOLE' if not k.err else 'DAMAGED'); return good and not k.err

def lst(a):
    _, f, k = openk(a.what)
    if not k.ok: raise Bad('no volume in it')
    for p, i, n in k.walk():
        if p.startswith(a.prefix): print('%s %o %d:%d %10d %s%s' % ('?-dl'[n['t']], n['mode'], n['uid'], n['gid'], n['size'], p, ' -> ' + b''.join(k.data_of(n)).decode('latin1') if n['t'] == 3 else ''))
    return True

def get(a):
    _, f, k = openk(a.what)
    for p, i, n in k.walk():
        if p == a.path:
            with open(a.out, 'wb') as o:
                for d in k.data_of(n): o.write(d)
            print('%d bytes' % n['size']); return True
    raise Bad('not saved: ' + a.path)

if __name__ == '__main__':
    P = argparse.ArgumentParser(); s = P.add_subparsers(dest='c', required=True)
    q = s.add_parser('make'); q.add_argument('root'); q.add_argument('--mb', type=int, default=0); q.add_argument('--leave', type=int, default=128); q.set_defaults(f=make)
    q.add_argument('--any-fs', action='store_true', help='test only')
    q = s.add_parser('check'); q.add_argument('what'); q.add_argument('--any-fs', action='store_true', help='test only'); q.set_defaults(f=check)
    q = s.add_parser('list'); q.add_argument('what'); q.add_argument('prefix', nargs='?', default='/'); q.set_defaults(f=lst)
    q = s.add_parser('get'); q.add_argument('what'); q.add_argument('path'); q.add_argument('out'); q.set_defaults(f=get)
    a = P.parse_args()
    try: sys.exit(0 if a.f(a) else 1)
    except Bad as e: print('STOP:', e); sys.exit(2)
