#!/usr/bin/env python3
# Host tests for src/drivers/media_fat.cpp on a real FAT32 image (mkfs.fat -s 8). Checks every
# normal step with fsck.fat, both FAT copies, FSInfo, a FAT parser and mtools.
import argparse, array, glob, hashlib, os, random, shutil, struct, subprocess, sys, tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '../../..'))
HARNESS_SRC = os.path.join(ROOT, 'tools/ktest/tests/media_fat_host.cpp')
MEDIA_SRC = os.path.join(ROOT, 'src/drivers/media_fat.cpp')
TMP = '/tmp/opencode'
SECTOR = 512
IMG_SIZE = 300 * 1024 * 1024


def run(cmd, **kw):
    if isinstance(cmd, str):
        cmd = ['bash', '-c', cmd]
    r = subprocess.run(cmd, capture_output=True, text=True, errors='replace', **kw)
    if r.returncode != 0:
        raise RuntimeError('%s failed rc=%s\n%s\n%s' % (' '.join(cmd), r.returncode, r.stdout[-1000:], r.stderr[-1000:]))
    return r


def build_harness():
    os.makedirs(TMP, exist_ok=True)
    out = os.path.join(TMP, 'media_fat_host')
    if (not os.path.exists(out) or
            os.path.getmtime(out) < max(os.path.getmtime(HARNESS_SRC), os.path.getmtime(MEDIA_SRC))):
        run(['g++', '-std=c++17', '-O2', '-Wall', '-Wextra', '-o', out, HARNESS_SRC, MEDIA_SRC])
    return out


class Fat:
    def __init__(self, path):
        self.path = path
        self.fd = os.open(path, os.O_RDONLY)
        self.size = os.fstat(self.fd).st_size
        bs = self.read(0, 512)
        self.bps = struct.unpack_from('<H', bs, 11)[0]
        self.spc = bs[13]
        self.rsvd = struct.unpack_from('<H', bs, 14)[0]
        self.nfats = bs[16]
        self.totsec = struct.unpack_from('<I', bs, 32)[0]
        self.fatsz = struct.unpack_from('<I', bs, 36)[0] * self.bps
        self.root = struct.unpack_from('<I', bs, 44)[0]
        self.clus = self.bps * self.spc
        self.fat_off = self.rsvd * self.bps
        self.data_off = self.fat_off + self.nfats * self.fatsz
        self.fsinfo = struct.unpack_from('<H', bs, 48)[0]
        self.bkboot = struct.unpack_from('<H', bs, 50)[0]
        fatsec = self.fatsz // self.bps
        self.cnt = (self.totsec - self.rsvd - self.nfats * fatsec) // self.spc
        self.fat = self.read(self.fat_off, self.fatsz)
        self.fat2 = self.read(self.fat_off + self.fatsz, self.fatsz) if self.nfats > 1 else self.fat

    def close(self):
        os.close(self.fd)

    def read(self, off, n):
        out = bytearray()
        while len(out) < n:
            b = os.pread(self.fd, n - len(out), off + len(out))
            if not b:
                break
            out += b
        return bytes(out)

    def fe(self, c):
        if c < 2 or c > self.cnt + 1:
            return None
        return struct.unpack_from('<I', self.fat, c * 4)[0] & 0x0FFFFFFF

    def chain(self, first, limit=0x400000):
        out = []
        c = first
        seen = set()
        while 2 <= c <= self.cnt + 1 and len(out) < limit:
            if c in seen:
                raise AssertionError('FAT chain loop at %d' % c)
            seen.add(c)
            out.append(c)
            n = self.fe(c)
            if n is None:
                raise AssertionError('FAT chain entry outside table %d' % c)
            if n >= 0x0FFFFFF8:
                return out
            if n == 0:
                raise AssertionError('FAT chain points to free cluster at %d' % c)
            c = n
        raise AssertionError('FAT chain does not terminate')

    def clus_off(self, c):
        return self.data_off + (c - 2) * self.clus

    def read_chain(self, first, size):
        if size == 0:
            return b''
        ch = self.chain(first)
        if len(ch) < (size + self.clus - 1) // self.clus:
            raise AssertionError('chain too short for size %d' % size)
        out = b''
        for c in ch:
            out += self.read(self.clus_off(c), self.clus)
            if len(out) >= size:
                break
        return out[:size]

    def list_entries(self):
        entries = []
        owners = {}

        def decode_short(e):
            base = bytearray()
            for k in range(8):
                if e[k] == 0x20:
                    break
                ch = 0xE5 if (k == 0 and e[0] == 0x05) else e[k]
                if (e[12] & 0x08) and 65 <= ch <= 90:
                    ch += 32
                base.append(ch)
            ext = bytearray()
            for k in range(8, 11):
                if e[k] == 0x20:
                    break
                ch = e[k]
                if (e[12] & 0x10) and 65 <= ch <= 90:
                    ch += 32
                ext.append(ch)
            s = base.decode('latin1')
            if ext:
                s += '.' + ext.decode('latin1')
            return s

        def walk(dc, prefix, is_root=False):
            slots = []
            started = False
            for c in self.chain(dc):
                d = self.read(self.clus_off(c), self.clus)
                for o in range(0, self.clus, 32):
                    e = d[o:o + 32]
                    if len(e) < 32 or e[0] == 0:
                        break
                    if e[0] == 0xE5:
                        slots = []; started = False
                        continue
                    if e[11] == 0x0F:
                        seq = e[0] & 0x1F
                        if e[0] & 0x40:
                            slots = []; started = True
                        elif not started:
                            slots = []
                            continue
                        if not (1 <= seq <= 20):
                            slots = []; started = False
                            continue
                        slots.append((seq, e, e[13]))
                        continue
                    if e[11] & 0x08:
                        slots = []; started = False
                        continue
                    short = decode_short(e)
                    if short in ('.', '..') or (is_root and e[11] & 0x10 and short in ('.', '..')):
                        slots = []; started = False
                        continue
                    long_name = None
                    if slots:
                        ck = slots[-1][2]
                        total = len(slots)
                        want_seq = total
                        chars = {}
                        ok = True
                        for seq, le, lck in slots:
                            if lck != ck or seq != want_seq:
                                ok = False
                                break
                            want_seq -= 1
                            units = []
                            for j in range(5):
                                units.append(struct.unpack_from('<H', le, 1 + 2 * j)[0])
                            for j in range(6):
                                units.append(struct.unpack_from('<H', le, 14 + 2 * j)[0])
                            for j in range(2):
                                units.append(struct.unpack_from('<H', le, 28 + 2 * j)[0])
                            chars[seq] = units
                        if ok and want_seq == 0:
                            us = []
                            for seq in range(1, total + 1):
                                us.extend(chars[seq])
                            while us and us[-1] in (0, 0xFFFF):
                                us.pop()
                            try:
                                long_name = b''.join(struct.pack('<H', u) for u in us).decode('utf-16le')
                            except Exception:
                                ok = False
                    slots = []; started = False
                    first = (struct.unpack_from('<H', e, 20)[0] << 16) | struct.unpack_from('<H', e, 26)[0]
                    size = struct.unpack_from('<I', e, 28)[0]
                    is_dir = bool(e[11] & 0x10)
                    name = long_name if long_name is not None else short
                    rel = (prefix + '/' + name) if prefix else name
                    if is_dir and first < 2:
                        continue
                    info = {'path': rel, 'name': name, 'short': short, 'is_dir': is_dir,
                            'first': first, 'size': 0 if is_dir else size, 'attr': e[11]}
                    entries.append(info)
                    if is_dir:
                        owners.setdefault(('dir', first), []).append(rel)
                        walk(first, rel)
                    else:
                        owners.setdefault(('file', first), []).append(rel)
        walk(self.root, '', True)
        return entries, owners

    def fs_name_utf8(self, rel):
        return rel


def list_mtools(img):
    env = dict(os.environ, LC_ALL='C.UTF-8')
    r = subprocess.run(['mdir', '-i', img, '-b', '-/', '::'], capture_output=True, text=True, errors='replace', env=env)
    if r.returncode != 0:
        raise AssertionError('mdir failed: ' + r.stdout + r.stderr)
    out = set()
    for line in r.stdout.splitlines():
        line = line.rstrip('\r')
        if line.startswith('::/'):
            p = line[3:]
            if p:
                out.add(p)
    return out


def mtools_hash(img, rel, use_short=False):
    env = dict(os.environ, LC_ALL='C.UTF-8')
    p = '::/' + rel
    r = subprocess.run(['mtype', '-i', img, p], capture_output=True, env=env)
    if r.returncode != 0:
        raise AssertionError('mtype %s failed: %s' % (p, r.stderr.decode('utf-8', 'replace')))
    return hashlib.sha256(r.stdout).hexdigest()


def check_fat_copies(f):
    if f.nfats < 1:
        raise AssertionError('no FAT')
    ref = f.read(f.fat_off, f.fatsz)
    for k in range(1, f.nfats):
        if f.read(f.fat_off + k * f.fatsz, f.fatsz) != ref:
            raise AssertionError('FAT copy %d differs from copy 0' % k)


def check_fsinfo(f, exact_count=True):
    if not f.fsinfo:
        return
    off = f.fsinfo * f.bps
    b = f.read(off, f.bps)
    if struct.unpack_from('<I', b, 0)[0] != 0x41615252 or struct.unpack_from('<I', b, 484)[0] != 0x61417272:
        return
    free, nxt = struct.unpack_from('<II', b, 488)
    if exact_count:
        ar = array.array('I')
        ar.frombytes(f.fat)
        if sys.byteorder != 'little':
            ar.byteswap()
        zeros = ar[2:f.cnt + 2].count(0)
        if free != 0xFFFFFFFF and free != zeros:
            raise AssertionError('FSInfo free count %d != actual %d' % (free, zeros))
        if free == 0xFFFFFFFF:
            raise AssertionError('FSInfo free count became unknown')
    if nxt != 0xFFFFFFFF and not (2 <= nxt <= f.cnt + 1):
        raise AssertionError('FSInfo next free %d out of range' % nxt)
    if f.bkboot:
        bb = f.read(f.bkboot * f.bps, f.bps)
        sec = struct.unpack_from('<H', bb, 48)[0]
        if sec and sec != f.fsinfo:
            b2 = f.read(sec * f.bps, f.bps)
            if (struct.unpack_from('<I', b2, 0)[0] == 0x41615252 and
                    struct.unpack_from('<I', b2, 484)[0] == 0x61417272):
                if struct.unpack_from('<II', b2, 488) != (free, nxt):
                    raise AssertionError('backup FSInfo differs')


def check_fsck(img, allow_fsinfo=False):
    r = subprocess.run(['fsck.fat', '-n', img], capture_output=True, text=True, errors='replace')
    out = (r.stdout + r.stderr).strip()
    lines = [x for x in out.splitlines() if x.strip()]
    if allow_fsinfo:
        lines = [x for x in lines if not x.startswith('Free cluster summary wrong') and
                 x.strip() not in ('Auto-correcting.', 'Leaving filesystem unchanged.')]
    low = '\n'.join(lines).lower()
    bad = ['warning', 'uninitialized', 'differences', 'unreferenced', 'orphan', 'lost', 'bad ', 'error', 'not ']
    rc_ok = (r.returncode == 0) or (allow_fsinfo and r.returncode == 1)
    if not rc_ok or any(x in low for x in bad):
        raise AssertionError('fsck not clean:\n' + out)
    if len(lines) > 2:
        raise AssertionError('fsck printed extra lines:\n' + out)


def inspect(img, files=None, dirs=None, mtools_names=False, mtools_hashes=False, allow_alias=False,
            exact_fsinfo=True, fsck=True, files_prefix='', hash_files=True, check_chains=True,
            hash_path=None, hash_val=None):
    f = Fat(img)
    try:
        entries, owners = f.list_entries()
        file_entries = [e for e in entries if not e['is_dir']]
        dir_entries = [e for e in entries if e['is_dir']]
        by_path = {}
        dup_groups = {}
        for e in file_entries:
            by_path[e['path']] = e
            if e['first'] >= 2:
                dup_groups.setdefault(e['first'], []).append(e)
        for first, grp in dup_groups.items():
            if len(grp) > 1 and not allow_alias:
                raise AssertionError('duplicate entries on chain %d: %s' % (first, [g['path'] for g in grp]))
        # chain ownership and hashes
        if check_chains:
            seen = {}
            for kind in ('dir', 'file'):
                for (k, first), names in owners.items():
                    if kind != k:
                        continue
                    if first < 2:
                        continue
                    try:
                        ch = f.chain(first)
                    except AssertionError as ex:
                        raise AssertionError('%s chain %d: %s' % (kind, first, ex))
                    for c in ch:
                        if c in seen and seen[c] != (kind, first):
                            raise AssertionError('cluster %d shared by %s and %s' % (c, seen[c], (kind, first)))
                        seen[c] = (kind, first)
        if hash_path and hash_val and hash_path in by_path:
            e = by_path[hash_path]
            got = hashlib.sha256(f.read_chain(e['first'], e['size'])).hexdigest()
            if got != hash_val:
                raise AssertionError('content mismatch %s' % hash_path)
        if files is not None:
            exp = {files_prefix + p: h for p, h in files.items()}
            if set(by_path.keys()) != set(exp.keys()):
                missing = sorted(set(exp) - set(by_path))[:5]
                extra = sorted(set(by_path) - set(exp))[:5]
                raise AssertionError('file names differ missing=%s extra=%s' % (missing, extra))
            if hash_files:
                for p, h in exp.items():
                    e = by_path[p]
                    data = f.read_chain(e['first'], e['size'])
                    got = hashlib.sha256(data).hexdigest()
                    if got != h:
                        raise AssertionError('content mismatch %s' % p)
        if dirs is not None:
            expd = {files_prefix + p for p in dirs}
            gotd = {e['path'] for e in dir_entries}
            if gotd != expd:
                raise AssertionError('dirs differ missing=%s extra=%s' % (sorted(expd - gotd)[:5], sorted(gotd - expd)[:5]))
        if mtools_names:
            mt = list_mtools(img)
            for p in (list(files.keys()) if files is not None else [e['path'] for e in file_entries]):
                full = files_prefix + p
                if any(ord(ch) > 0xFFFF for ch in full):
                    continue
                if full not in mt:
                    raise AssertionError('mtools does not list ' + full)
        if mtools_hashes and files is not None:
            for p in files:
                full = files_prefix + p
                e = by_path[full]
                if any(ord(ch) > 0xFFFF for ch in full):
                    # non-BMP names are read through their 8.3 alias by mtools
                    comps = full.split('/')
                    short_path = '/'.join(comps[:-1] + [e['short']])
                    h = mtools_hash(img, short_path)
                else:
                    h = mtools_hash(img, full)
                if h != files[p]:
                    raise AssertionError('mtools content mismatch ' + full)
        if fsck:
            check_fsck(img)
        check_fat_copies(f)
        check_fsinfo(f, exact_fsinfo)
        return entries
    finally:
        f.close()


def patch_lfn_name(img, dir_rel, old_name, new_name):
    f = Fat(img)
    entries, _ = f.list_entries()
    ent = [e for e in entries if e['path'] == dir_rel + '/' + old_name and not e['is_dir']]
    if not ent:
        f.close()
        raise AssertionError('patch source missing: ' + old_name)
    # walk to the directory cluster chain by locating the directory entry
    parts = dir_rel.split('/')
    dc = f.root
    for p in parts:
        es, _ = f.list_entries()
        e = [x for x in es if x['path'] == '/'.join(parts[:parts.index(p) + 1]) and x['is_dir']]
        if not e:
            f.close(); raise AssertionError('patch dir missing ' + p)
        dc = e[0]['first']
    slots = []
    short_ent = None
    for c in f.chain(dc):
        base = f.clus_off(c) + 0
        # re-read entire directory each cluster through parser mapping is awkward; use raw scan
    # raw scan of the directory chain
    for c in f.chain(dc):
        d = f.read(f.clus_off(c), f.clus)
        for o in range(0, f.clus, 32):
            e = d[o:o+32]
            if e[0] == 0:
                break
            if e[0] == 0xE5:
                slots = []
                continue
            if e[11] == 0x0F:
                slots.append((f.clus_off(c) + o, e))
                continue
            # decode short name to know if this is our file
            base = bytearray()
            for k in range(8):
                if e[k] == 0x20: break
                ch = 0xE5 if (k == 0 and e[0] == 0x05) else e[k]
                if (e[12] & 0x08) and 65 <= ch <= 90: ch += 32
                base.append(ch)
            ext = bytearray()
            for k in range(8, 11):
                if e[k] == 0x20: break
                ch = e[k]
                if (e[12] & 0x10) and 65 <= ch <= 90: ch += 32
                ext.append(ch)
            sn = base.decode('latin1') + (('.' + ext.decode('latin1')) if ext else '')
            if sn == ent[0]['short']:
                short_ent = (f.clus_off(c) + o, e)
                break
            slots = []
        if short_ent:
            break
    f.close()
    if not short_ent:
        raise AssertionError('raw short entry not found')
    units = list(new_name.encode('utf-16le'))
    us = [units[i] | (units[i+1] << 8) for i in range(0, len(units), 2)]
    if not slots or len(us) > len(slots) * 13:
        raise AssertionError('new name does not fit slots %d' % len(slots))
    full = us + [0] + [0xFFFF] * (len(slots) * 13 - len(us) - 1)
    with open(img, 'r+b') as fh:
        for off, e in slots:
            seq = e[0] & 0x1F
            part = full[(seq - 1) * 13: seq * 13]
            e2 = bytearray(e)
            for j in range(5):
                struct.pack_into('<H', e2, 1 + 2 * j, part[j])
            for j in range(6):
                struct.pack_into('<H', e2, 14 + 2 * j, part[5 + j])
            for j in range(2):
                struct.pack_into('<H', e2, 28 + 2 * j, part[11 + j])
            fh.seek(off)
            fh.write(e2)


def new_image(path):
    with open(path, 'wb') as fh:
        fh.truncate(IMG_SIZE)
    env = dict(os.environ, LC_ALL='C.UTF-8')
    r = subprocess.run(['mkfs.fat', '-F', '32', '-s', '8', '-S', '512', '-n', 'TEST', path],
                       capture_output=True, text=True, env=env)
    if r.returncode != 0:
        raise RuntimeError('mkfs.fat failed: ' + r.stdout + r.stderr)


def sparse_copy(src, dst):
    run(['cp', '--sparse=always', src, dst])


def mtools_add(img, hostdir, target='::/MEDIA/'):
    env = dict(os.environ, LC_ALL='C.UTF-8')
    r = subprocess.run(['mcopy', '-s', '-i', img, hostdir, target],
                       capture_output=True, text=True, errors='replace', env=env)
    if r.returncode != 0:
        raise RuntimeError('mcopy failed: ' + r.stdout + r.stderr)


def harness(bin_path, img, args, trace=None):
    cmd = [bin_path, img]
    if trace:
        cmd += ['--trace', trace]
    cmd += args
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError('harness failed: ' + r.stdout + r.stderr)
    out = r.stdout.strip()
    if not out.startswith('rc='):
        raise RuntimeError('bad harness output: ' + out + r.stderr)
    return int(out.splitlines()[-1][3:])


def inspect_entry_hash(img, full_path, expected_hash):
    f = Fat(img)
    try:
        entries, _ = f.list_entries()
        hit = [e for e in entries if not e['is_dir'] and e['path'] == full_path]
        if len(hit) != 1:
            raise AssertionError('entry count %d for %s' % (len(hit), full_path))
        h = hashlib.sha256(f.read_chain(hit[0]['first'], hit[0]['size'])).hexdigest()
        if h != expected_hash:
            raise AssertionError('content mismatch ' + full_path)
    finally:
        f.close()


def rand_name(rng, folder_names, unicode_ok=True):
    kind = rng.randrange(8)
    if kind == 0:
        n = rng.choice([1, 2, 3, 8, 12, 13, 14, 25, 26, 27, 39, 40, 52, 65, 78, 100])
        alphabet = 'abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 _-'
        s = ''.join(rng.choice(alphabet) for _ in range(n))
        if not s or s.endswith((' ', '.')) or s in ('.', '..'):
            s = 'x' + s + 'y'
        if s.endswith(' '):
            s = s[:-1] + 'q'
        return s
    if kind == 1:
        return 'Ümlaut ' + str(rng.randrange(100000)) + ' Clip.mp4'
    if kind == 2:
        return 'مرحبا ' + str(rng.randrange(100000)) + ' Clip.mp4'
    if kind == 3 and unicode_ok:
        return '😀 ' + str(rng.randrange(100000)) + ' Clip.mp4'
    if kind == 4:
        base = 'Mixed Case Name ' + str(rng.randrange(100000))
        return base.swapcase() + '.MP4'
    if kind == 5:
        n = rng.choice([12, 13, 26, 27, 38, 39, 64, 65])
        return ('r' * (n - 8)) + ('%06d' % rng.randrange(1000000)) + '.txt'
    if kind == 6:
        return 'short%04d.txt' % rng.randrange(10000)
    return 'A' + str(rng.randrange(100)) + ' clip.mp4'


def flatten_model(model):
    out = {}
    for folder, items in model.items():
        for name, h in items.items():
            out['MEDIA/%s/%s' % (folder, name)] = h
    return out


def check_model(img, model, dirs, hash_all=False, mtools=False, hash_path=None, hash_val=None):
    files = flatten_model(model)
    entries = inspect(img, files, dirs, mtools_names=mtools, mtools_hashes=False,
                      hash_files=hash_all, exact_fsinfo=True, check_chains=hash_all,
                      hash_path=hash_path, hash_val=hash_val)
    if mtools:
        # mtools hashes separately, skipping non-BMP names (short alias path)
        f = Fat(img)
        try:
            ents = f.list_entries()[0]
        finally:
            f.close()
        by = {e['path']: e for e in ents if not e['is_dir']}
        for p, h in files.items():
            e = by[p]
            full = p
            if any(ord(ch) > 0xFFFF for ch in full):
                comps = full.split('/')
                full = '/'.join(comps[:-1] + [e['short']])
            if mtools_hash(img, full) != h:
                raise AssertionError('mtools content mismatch ' + p)
    return entries


def run_random(img, dirs, files, bin_path, seed, ops):
    rng = random.Random(seed)
    model = {}
    for folder in ['S125', 'S126', 'S127', 'S128', 'S255', 'S256', 'Names', 'Frag', 'Gap']:
        model[folder] = {}
    for full, h in files.items():
        parts = full.split('/')
        if len(parts) >= 3 and parts[0] == 'MEDIA' and parts[1] in model:
            folder = parts[1]
            name = '/'.join(parts[2:])
            if '/' not in name:
                model[folder][name] = h
    total_files = sum(len(v) for v in model.values())
    for step in range(ops):
        folders = [d for d, items in model.items() if items]
        folder = rng.choice(folders)
        items = model[folder]
        names = list(items.keys())
        if rng.random() < 0.10:
            # delete
            old = rng.choice(names)
            rc = harness(bin_path, img, ['remove', folder + '/' + old])
            if rc != 0:
                raise AssertionError('random remove failed rc=%d step=%d path=%s' % (rc, step, old))
            h = items.pop(old)
            if any(ord(ch) > 0xFFFF for ch in old):
                pass
            total_files -= 1
            continue
        old = rng.choice(names)
        h = items[old]
        r = rng.random()
        if r < 0.05:
            bad = rng.choice(['', 'bad:name', 'bad*name', 'bad?name', 'bad.name.', 'badname ',
                              'bad\name', 'bad/name'])
            if bad == old or bad in items:
                bad = 'bad:name'
            rc = harness(bin_path, img, ['rename', folder + '/' + old, folder + '/' + bad])
            if rc != 8:
                raise AssertionError('random invalid rename rc=%d step=%d bad=%r' % (rc, step, bad))
        elif r < 0.10:
            cands = [x for x in names if x.lower() != old.lower()] or names
            new = rng.choice(cands)
            if new.lower() == old.lower():
                continue
            rc = harness(bin_path, img, ['rename', folder + '/' + old, folder + '/' + new])
            if rc != 7:
                raise AssertionError('random existing rename rc=%d step=%d -> %r' % (rc, step, new))
        elif r < 0.20:
            new = old.swapcase()
            if new == old:
                new = old + 'X'
            fold = {x.lower() for x in names if x != old}
            if new.lower() in fold:
                continue
            rc = harness(bin_path, img, ['rename', folder + '/' + old, folder + '/' + new])
            if rc != 0:
                raise AssertionError('random case rename rc=%d step=%d %r -> %r' % (rc, step, old, new))
            items.pop(old); items[new] = h
            old_full = 'MEDIA/%s/%s' % (folder, old)
            new_full = 'MEDIA/%s/%s' % (folder, new)
        else:
            fold = {x.lower() for x in names}
            new = None
            for _ in range(50):
                cand = rand_name(rng, names)
                if cand.lower() not in fold and cand not in ('.', '..') and not cand.endswith((' ', '.')):
                    new = cand
                    break
            if new is None:
                continue
            rc = harness(bin_path, img, ['rename', folder + '/' + old, folder + '/' + new])
            if rc != 0:
                raise AssertionError('random rename rc=%d step=%d %r -> %r' % (rc, step, old, new))
            items.pop(old); items[new] = h
            old_full = 'MEDIA/%s/%s' % (folder, old)
            new_full = 'MEDIA/%s/%s' % (folder, new)
        # changed file still has content, and full image checks
        hp = None
        if 'new_full' in locals():
            hp = new_full
            del new_full
        check_model(img, model, dirs, hash_all=False, mtools=False,
                    hash_path=hp, hash_val=(h if hp else None))
        if step % 500 == 0:
            check_model(img, model, dirs, hash_all=True, mtools=False)
            print('random step', step, flush=True)
        if step % 1000 == 999:
            check_model(img, model, dirs, hash_all=True, mtools=True)
            print('random mtools full', step, flush=True)
    check_model(img, model, dirs, hash_all=True, mtools=True)
    print('RANDOM PASS ops=%d files_left=%d' % (ops, total_files))

def first_map(img):
    f = Fat(img)
    try:
        entries, _ = f.list_entries()
        return {e['path']: e['first'] for e in entries if not e['is_dir']}
    finally:
        f.close()


def parse_paths_first(img):
    f = Fat(img)
    try:
        entries, _ = f.list_entries()
        return entries
    finally:
        f.close()


def check_power_prefix(img, exp_path_first, target_old, target_new, is_delete, folder,
                       target_first, allow_aliases=True):
    entries = parse_paths_first(img)
    files = [e for e in entries if not e['is_dir']]
    exp_firsts = set(exp_path_first.values())
    groups = {}
    path_entries = {}
    for e in files:
        if e['first'] < 2:
            raise AssertionError('live entry with no first cluster: %s' % e['path'])
        if e['first'] not in exp_firsts:
            raise AssertionError('unknown chain first %d path %s' % (e['first'], e['path']))
        if e['first'] == target_first and not e['path'].startswith('MEDIA/%s/' % folder):
            raise AssertionError('target alias escaped folder: %s' % e['path'])
        groups.setdefault(e['first'], []).append(e)
        path_entries.setdefault(e['path'], []).append(e)
    skipped = {target_old}
    if target_new is not None:
        skipped.add(target_new)
    first_to_path = {}
    for p, fr in exp_path_first.items():
        first_to_path.setdefault(fr, []).append(p)
    for p, fr in exp_path_first.items():
        if p in skipped:
            continue
        hit = path_entries.get(p, [])
        if len(hit) != 1 or hit[0]['first'] != fr:
            raise AssertionError('prefix lost/moved %s (want first %d got %s)' % (p, fr, [(x['path'], x['first']) for x in hit]))
    for fr, g in groups.items():
        if fr == target_first:
            continue
        paths = [x['path'] for x in g]
        if len(paths) != 1:
            raise AssertionError('alias for non-target chain %d on %s' % (fr, paths))
        want = [p for p in first_to_path.get(fr, []) if p not in skipped]
        if not want or paths[0] != want[0]:
            raise AssertionError('alias for non-target %s on %s' % (want, paths[0]))
    tgt_entries = groups.get(target_first, [])
    if not is_delete and not tgt_entries:
        raise AssertionError('rename target has no entry (old=%s new=%s)' % (target_old, target_new))
    dups = [g for g in groups.values() if len(g) > 1]
    if dups and not allow_aliases:
        raise AssertionError('duplicate entries: %s' % [[x['path'] for x in g] for g in dups])
    for g in dups:
        if g[0]['first'] != target_first:
            raise AssertionError('non-target duplicate chain %d: %s' % (g[0]['first'], [x['path'] for x in g]))
    return files, tgt_entries, dups


def check_power_repair(img, tmpimg, exp_path_first, target_old, target_new, is_delete, folder,
                       target_first, target_hash=None, orig_hash_by_first=None):
    sparse_copy(img, tmpimg)
    subprocess.run(['fsck.fat', '-a', tmpimg], capture_output=True, text=True, errors='replace')
    entries = parse_paths_first(tmpimg)
    files = [e for e in entries if not e['is_dir']]
    exp_firsts = set(exp_path_first.values())
    path_entries = {}
    first_entries = {}
    for e in files:
        path_entries.setdefault(e['path'], []).append(e)
        first_entries.setdefault(e['first'], []).append(e)
    skipped = {target_old}
    if target_new is not None:
        skipped.add(target_new)
    for p, fr in exp_path_first.items():
        if p in skipped:
            continue
        hit = path_entries.get(p, [])
        if len(hit) != 1 or hit[0]['first'] != fr:
            raise AssertionError('fsck repair lost %s (want %d got %s)' % (p, fr, [(x['path'], x['first']) for x in hit]))
    tgt = first_entries.get(target_first, [])
    if not is_delete and not tgt:
        raise AssertionError('fsck repair removed rename target')
    for e in files:
        bn = e['path'].rsplit('/', 1)[-1]
        if bn.upper().startswith('FSCK') and len(bn) == 12 and bn[4:8].isdigit() and bn[8] == '.' and bn[9:].isalnum():
            continue   # fsck's reclaimed orphan (lost cluster / orphan LFN) file
        if e['first'] not in exp_firsts:
            raise AssertionError('fsck repair has unknown chain %d path %s size=%d' % (e['first'], e['path'], e['size']))
    check_fat_copies(Fat(tmpimg))


def clean_paths_first(img, path2first, target_hash=None, target_path=None, allow_fsinfo=False):
    entries = parse_paths_first(img)
    files = {e['path']: e for e in entries if not e['is_dir']}
    if set(files.keys()) != set(path2first.keys()):
        raise AssertionError('final names differ missing=%s extra=%s' % (
            sorted(set(path2first) - set(files))[:5], sorted(set(files) - set(path2first))[:5]))
    for p, fr in path2first.items():
        if files[p]['first'] != fr:
            raise AssertionError('final first differs %s' % p)
    check_fsck(img, allow_fsinfo)
    f = Fat(img)
    try:
        check_fat_copies(f)
        check_fsinfo(f, not allow_fsinfo)
    finally:
        f.close()
    if target_path and target_hash:
        inspect_entry_hash(img, target_path, target_hash)


def trace_records(path):
    data = open(path, 'rb').read()
    recs = []
    step = 8 + SECTOR
    if len(data) % step:
        raise AssertionError('bad trace size')
    for off in range(0, len(data), step):
        recs.append((struct.unpack_from('<Q', data, off)[0], data[off+8:off+step]))
    return recs


def apply_record(path, off, data):
    fd = os.open(path, os.O_WRONLY)
    try:
        os.pwrite(fd, data, off)
    finally:
        os.close(fd)


def run_power(power_base, files0, dirs0, bin_path, seed, ops):
    rng = random.Random(seed)
    initial_first = first_map(power_base)
    # model maps full path -> first (all files, all dirs below MEDIA)
    for p in initial_first:
        if p not in files0:
            raise AssertionError('first_map path missing model: ' + p)
    for p in files0:
        if p not in initial_first:
            raise AssertionError('model path missing in image: ' + p)
    workdir = tempfile.mkdtemp(prefix='power_', dir=TMP)
    try:
        cur = os.path.join(workdir, 'cur.img')
        work = os.path.join(workdir, 'work.img')
        temp = os.path.join(workdir, 'prefix.img')
        repair = os.path.join(workdir, 'repair.img')
        recimg = os.path.join(workdir, 'rec.img')
        tracef = os.path.join(workdir, 'trace.bin')
        sparse_copy(power_base, cur)
        model_paths = dict(initial_first)
        hashes = dict(files0)
        total_prefixes = 0
        for opi in range(ops):
            folders = {}
            for p in model_paths:
                parts = p.split('/')
                if len(parts) == 3 and parts[0] == 'MEDIA':
                    folders.setdefault(parts[1], []).append(parts[2])
            fnames = [f for f, xs in folders.items() if xs]
            folder = rng.choice(fnames)
            names = folders[folder]
            old = rng.choice(names)
            old_full = 'MEDIA/%s/%s' % (folder, old)
            target_first = model_paths[old_full]
            target_hash = hashes[old_full]
            is_delete = rng.random() < 0.15
            new = None
            if not is_delete:
                # bias toward names that change LFN slot counts
                choices = []
                for ln in [1, 5, 12, 13, 14, 25, 26, 27, 38, 39, 52, 65, 78, 100]:
                    s = ''.join(rng.choice('abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 _-') for _ in range(ln))
                    if s and not s.endswith((' ', '.')) and s not in ('.', '..'):
                        choices.append(s)
                if rng.random() < 0.2:
                    choices += ['Ümlaut Clip %d.mp4' % rng.randrange(1000),
                                'مرحبا Clip %d.mp4' % rng.randrange(1000),
                                '😀 Clip %d.mp4' % rng.randrange(1000)]
                fold = {x.lower() for x in names if x != old}
                for cand in rng.sample(choices, len(choices)):
                    if cand.lower() not in fold and cand != old:
                        new = cand
                        break
                if new is None:
                    is_delete = True
            sparse_copy(power_base, work)
            if os.path.exists(tracef):
                os.unlink(tracef)
            if is_delete:
                rc = harness(bin_path, work, ['remove', folder + '/' + old], trace=tracef)
                target_new = None
                new_full = None
            else:
                rc = harness(bin_path, work, ['rename', folder + '/' + old, folder + '/' + new], trace=tracef)
                target_new = 'MEDIA/%s/%s' % (folder, new)
                new_full = target_new
            if rc != 0:
                raise AssertionError('power op final rc=%d op=%d %s' % (rc, opi, (folder, old, new, is_delete)))
            recs = trace_records(tracef)
            # final state normal
            exp_after = dict(model_paths)
            del exp_after[old_full]
            # target_first stays same for rename; delete removes it
            if not is_delete:
                exp_after[new_full] = target_first
            # use model paths after for final clean check
            hashes_after = None
            sparse_copy(power_base, temp)
            dup_cuts = 0
            for n in range(len(recs) + 1):
                if n:
                    apply_record(temp, recs[n-1][0], recs[n-1][1])
                total_prefixes += 1
                files, tgt_entries, dups = check_power_prefix(temp, model_paths, old_full, new_full,
                                                              is_delete, folder, target_first, True)
                # repair copy must not lose data
                check_power_repair(temp, repair, model_paths, old_full, new_full, is_delete,
                                   folder, target_first)
                if dups:
                    dup_cuts += 1
                    paths = [x['path'] for x in dups[0]]
                    def valid_alias(p):
                        leaf = p.rsplit('/', 1)[-1]
                        return all(not (ord(ch) < 32 or 0x7f <= ord(ch) <= 0x9f) and ch not in '"*:<>?|\\/' for ch in leaf)
                    pref = target_new if target_new in paths else target_old
                    if pref in paths and valid_alias(pref):
                        dup_rel = pref
                    else:
                        vp = [p for p in paths if valid_alias(p)]
                        dup_rel = vp[0] if vp else paths[0]
                    if dup_rel.startswith('MEDIA/'):
                        dup_rel = dup_rel[len('MEDIA/'):]
                    if not is_delete:
                        # retry a rename from one alias; duplicates must be cleaned
                        sparse_copy(temp, recimg)
                        recname = 'Recovered %d %d.mp4' % (opi, n)
                        r2 = harness(bin_path, recimg, ['rename', dup_rel, folder + '/' + recname])
                        if r2 != 0:
                            raise AssertionError('duplicate recovery rename rc=%d op=%d cut=%d' % (r2, opi, n))
                        rec_full = 'MEDIA/%s/%s' % (folder, recname)
                        rec_exp = dict(model_paths)
                        del rec_exp[old_full]
                        rec_exp[rec_full] = target_first
                        clean_paths_first(recimg, rec_exp, target_hash, rec_full, allow_fsinfo=True)
                    else:
                        # deleting the alias must clean every alias and free the chain once
                        sparse_copy(temp, recimg)
                        r2 = harness(bin_path, recimg, ['remove', dup_rel])
                        if r2 != 0:
                            raise AssertionError('duplicate recovery remove rc=%d op=%d cut=%d' % (r2, opi, n))
                        rec_exp = dict(model_paths)
                        del rec_exp[old_full]
                        clean_paths_first(recimg, rec_exp, allow_fsinfo=True)
            if dup_cuts:
                print('power op %d cut=%d trace=%d dup_cuts=%d' % (opi, len(recs), len(recs), dup_cuts), flush=True)
            # final normal check exact paths
            clean_paths_first(work, exp_after, target_hash, new_full if not is_delete else None)
            if opi % 20 == 19:
                print('power ops %d prefixes %d' % (opi + 1, total_prefixes), flush=True)
        print('POWER PASS ops=%d prefixes=%d' % (ops, total_prefixes))
    finally:
        shutil.rmtree(workdir, ignore_errors=True)

def pf(s):
    return s


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--full', action='store_true')
    ap.add_argument('--power', action='store_true')
    ap.add_argument('--random', action='store_true')
    ap.add_argument('--random-ops', type=int, default=5000)
    ap.add_argument('--power-ops', type=int, default=200)
    ap.add_argument('--seed', type=int, default=12345)
    args = ap.parse_args()
    bin_path = build_harness()
    root = tempfile.mkdtemp(prefix='media_fat_test_', dir=TMP)
    try:
        img = os.path.join(root, 'base.img')
        new_image(img)
        rng = random.Random(args.seed)
        # build host tree
        src = os.path.join(root, 'src')
        media = os.path.join(src, 'MEDIA')
        os.makedirs(media)
        files = {}
        dirs = {'MEDIA'}
        for folder, count in [('S0', 0), ('S125', 125), ('S126', 126), ('S127', 127),
                              ('S128', 128), ('S255', 255), ('S256', 256)]:
            d = os.path.join(media, folder)
            os.makedirs(d)
            dirs.add('MEDIA/' + folder)
            for i in range(count):
                name = 'F%03d.TXT' % i
                rel = 'MEDIA/%s/%s' % (folder, name)
                data = (rel + '\n').encode('utf-8')
                with open(os.path.join(d, name), 'wb') as fh:
                    fh.write(data)
                files[rel] = hashlib.sha256(data).hexdigest()
        # root folder with long, unicode, and normal names
        d = os.path.join(media, 'Names')
        os.makedirs(d)
        dirs.add('MEDIA/Names')
        names = ['My Long Clip.mp4', 'A Much Longer Renamed Media Clip.mp4',
                 'Ümlaut Clip.mp4', 'مرحبا Clip.mp4', 'short.txt',
                 'ThirteenChars', 'TwelveChars.', '1234567890123.mp4']
        for i, nm in enumerate(names):
            if nm.endswith('.'):
                nm = nm[:-1] + 'x'
            if nm not in names:
                names[i] = nm
            data = ('named-%d-%s\n' % (i, nm)).encode('utf-8')
            with open(os.path.join(d, nm), 'wb') as fh:
                fh.write(data)
            files['MEDIA/Names/' + nm] = hashlib.sha256(data).hexdigest()
        emoji_placeholder = 'XX Clip.mp4'
        emoji_data = b'emoji-content\n'
        with open(os.path.join(d, emoji_placeholder), 'wb') as fh:
            fh.write(emoji_data)
        files['MEDIA/Names/' + emoji_placeholder] = hashlib.sha256(emoji_data).hexdigest()
        # fragmented directory: first cluster, then another folder, then grow
        for nm in ('Frag', 'Gap'):
            os.makedirs(os.path.join(media, nm))
            dirs.add('MEDIA/' + nm)

        # copy folders one at a time so Frag's directory extension comes after Gap gets a cluster
        os.makedirs(os.path.join(src, 'frag'), exist_ok=True)
        for i in range(126):
            nm = 'G%03d.TXT' % i
            data = ('frag-%d' % i).encode()
            with open(os.path.join(src, 'frag', nm), 'wb') as fh:
                fh.write(data)
            rel = 'MEDIA/Frag/' + nm
            files[rel] = hashlib.sha256(data).hexdigest()
        # create MEDIA dirs and seed in an order that leaves Frag split
        run(['mmd', '-i', img, '::/MEDIA'])
        run(['mmd', '-i', img, '::/MEDIA/S0'])
        for folder in ['S125', 'S126', 'S127', 'S128', 'S255', 'S256']:
            run(['mmd', '-i', img, '::/MEDIA/' + folder])
            host = os.path.join(media, folder)
            r = subprocess.run(['mcopy', '-s', '-i', img] + glob.glob(host + '/*') + ['::/MEDIA/%s/' % folder],
                               capture_output=True, text=True, errors='replace',
                               env=dict(os.environ, LC_ALL='C.UTF-8'))
            if r.returncode != 0:
                raise RuntimeError(r.stdout + r.stderr)
        mtools_add(img, os.path.join(media, 'Names'), '::/MEDIA/')
        # Frag first cluster, Gap next, then the rest of Frag
        run(['mmd', '-i', img, '::/MEDIA/Frag'])
        run(['mmd', '-i', img, '::/MEDIA/Gap'])
        frag_host = os.path.join(src, 'frag')
        sub1 = os.path.join(src, 'frag1')
        sub2 = os.path.join(src, 'frag2')
        os.makedirs(sub1); os.makedirs(sub2)
        for i in range(126):
            nm = 'G%03d.TXT' % i
            os.link(os.path.join(frag_host, nm), os.path.join(sub1, nm))
        for i in range(126, 132):
            nm = 'G%03d.TXT' % i
            data = ('frag-%d' % i).encode()
            with open(os.path.join(sub2, nm), 'wb') as fh:
                fh.write(data)
            files['MEDIA/Frag/' + nm] = hashlib.sha256(data).hexdigest()
        for sub in (sub1, sub2):
            r = subprocess.run(['mcopy', '-s', '-i', img] + glob.glob(sub + '/*') + ['::/MEDIA/Frag/'],
                               capture_output=True, text=True, errors='replace',
                               env=dict(os.environ, LC_ALL='C.UTF-8'))
            if r.returncode != 0:
                raise RuntimeError(r.stdout + r.stderr)

        patch_lfn_name(img, 'MEDIA/Names', emoji_placeholder, '😀 Clip.mp4')
        files['MEDIA/Names/😀 Clip.mp4'] = files.pop('MEDIA/Names/' + emoji_placeholder)
        inspect(img, files, dirs, mtools_names=True, mtools_hashes=True,
                files_prefix='')
        power_base = os.path.join(root, 'power_base.img')
        sparse_copy(img, power_base)
        files0 = dict(files)
        dirs0 = set(dirs)
        # sanity: Frag directory chain is fragmented
        f = Fat(img)
        fe = {e['path']: e for e in f.list_entries()[0]}
        frag_first = fe['MEDIA/Frag']['first']
        ch = f.chain(frag_first)
        if len(ch) < 2 or ch[1] == ch[0] + 1:
            raise AssertionError('Frag chain not fragmented: %s' % ch)
        f.close()

        # deterministic boundary and validation steps
        def rename(old, new, rc=0):
            got = harness(bin_path, img, ['rename', old, new])
            if got != rc:
                raise AssertionError('rename %r -> %r rc=%d want %d' % (old, new, got, rc))
            if rc == 0:
                h = files.pop('MEDIA/' + old)
                files['MEDIA/' + new] = h
        def remove(old, rc=0):
            got = harness(bin_path, img, ['remove', old])
            if got != rc:
                raise AssertionError('remove %r rc=%d want %d' % (old, got, rc))
            if rc == 0:
                files.pop('MEDIA/' + old)

        # 4 KB cluster boundary: 125 slots used, marker at 125, 3 slots tail, new needs 5 slots
        rename('S125/F000.TXT', 'S125/This is a much longer name for the target file.txt')
        inspect(img, files, dirs, mtools_names=True, mtools_hashes=True)
        # grow LFN in place across the 13/26/27 boundaries
        rename('Names/My Long Clip.mp4', 'Names/A Much Longer Renamed Media Clip Two.mp4')
        inspect(img, files, dirs, mtools_names=True, mtools_hashes=True)
        # case-only rename of the same entry, both directions
        rename('Names/short.txt', 'Names/SHORT.TXT')
        inspect(img, files, dirs, mtools_names=True, mtools_hashes=True)
        rename('Names/SHORT.TXT', 'Names/Short.Txt')
        inspect(img, files, dirs, mtools_names=True, mtools_hashes=True)
        # invalid and duplicate names are refused
        for bad in ['', 'bad:name', 'bad*name', 'bad?name', 'bad"name', 'bad<name', 'bad>name',
                    'bad|name', 'bad\\name', 'bad/name', 'badname.', 'badname ', '.', '..']:
            rename('Names/Short.Txt', 'Names/' + bad, 8)
        rename('Names/Short.Txt', 'Names/1234567890123.mp4', 7)
        rename('Names/Short.Txt', 'Names/Ümlaut Clip.mp4', 7)
        rename('Names/Ümlaut Clip.mp4', 'Names/ÜMLAUT CLIP.MP4')
        inspect(img, files, dirs, mtools_names=True, mtools_hashes=True)
        rename('Names/😀 Clip.mp4', 'Names/😀 Renamed Clip.mp4')
        inspect(img, files, dirs, mtools_names=True, mtools_hashes=True)
        # deletes a nested file. Only files are removed, folders stay.
        remove('Names/مرحبا Clip.mp4')
        inspect(img, files, dirs, mtools_names=True, mtools_hashes=True)
        remove('Frag/G130.TXT')
        inspect(img, files, dirs, mtools_names=True, mtools_hashes=True)
        # combined preceding E5 run + tail, no directory extension
        # S127 has 127 slots used, marker at 127, one tail slot. Delete 6 files to
        # leave a run, then a long rename in the same folder must use run + tail
        for i in range(121, 127):
            remove('S127/F%03d.TXT' % i)
        inspect(img, files, dirs, mtools_names=True, mtools_hashes=True)
        # after delete, slots 121..126 are E5, marker at 127 and one tail slot.
        # a 75-byte name needs 6 LFN slots plus the short entry = 7: only the
        # combination 6 E5 + tail 1 fits without extending the cluster
        long75 = 'c' * 71 + '.mp4'
        if len(long75) != 75:
            raise AssertionError('bad long75 length')
        f0 = Fat(img)
        s127_before = [e for e in f0.list_entries()[0] if e['path'] == 'MEDIA/S127'][0]['first']
        ch_before = f0.chain(s127_before)
        f0.close()
        rename('S127/F000.TXT', 'S127/' + long75)
        f0 = Fat(img)
        s127_after = [e for e in f0.list_entries()[0] if e['path'] == 'MEDIA/S127'][0]['first']
        ch_after = f0.chain(s127_after)
        f0.close()
        if len(ch_after) != len(ch_before):
            raise AssertionError('combined E5 run + tail unexpectedly extended the directory %s -> %s' % (ch_before, ch_after))
        inspect(img, files, dirs, mtools_names=True, mtools_hashes=True)

        print('DETERMINISTIC PASS')
        if args.random:
            rb = os.path.join(root, 'random.img')
            sparse_copy(img, rb)
            run_random(rb, dirs, files, bin_path, args.seed, args.random_ops)
        if args.power:
            run_power(power_base, files0, dirs0, bin_path, args.seed, args.power_ops)
    finally:
        shutil.rmtree(root, ignore_errors=True)


if __name__ == '__main__':
    main()
