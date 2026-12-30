# klib.py: frozen starts for Kurono tests in QEMU/KVM.
# One boot is frozen once (guest ram in a file, device state in a small stream, disk in a qcow2 overlay);
# every test then runs on a copy on write restore of it with its own disk overlay.
import os, re, sys, json, time, shutil, socket, hashlib, fcntl, zlib, struct, subprocess, tempfile, filecmp, contextlib

FAST = os.environ.get('KTEST_HOME', '$HOME/kw/fast')
QEMU = os.environ.get('KTEST_QEMU', '$HOME/kw/qemu-fast/qemu-10.0.13/build/qemu-system-x86_64')
GOLD = os.environ.get('KTEST_GOLD', '$HOME/kw/gold')          # laptop.img + laptop.vars, only ever read
CODE = '/usr/share/OVMF/OVMF_CODE_4M.fd'
CACHE, RUNS = FAST + '/cache', FAST + '/run'
P5 = 3429306368 * 512                                         # KURONO partition on the owner's table
MEM, SMP = os.environ.get('KTEST_MEM', '2G'), int(os.environ.get('KTEST_SMP', '4'))
REV = 5                                                       # bump when the machine layout changes


class Bad(Exception):
    """the test ran and the system did the wrong thing"""


class NotRun(Exception):
    """the test could not be run; never counted as ok"""


def sh(cmd, ok=False):
    r = subprocess.run(cmd, shell=True, text=True, capture_output=True, errors='replace')
    if r.returncode and not ok:
        raise NotRun('%s -> %d %s' % (cmd, r.returncode, r.stderr[-300:]))
    return r


@contextlib.contextmanager
def lock(name, shared=False):
    os.makedirs(FAST, exist_ok=True)
    f = open('%s/.%s.lock' % (FAST, name), 'w')
    fcntl.flock(f, fcntl.LOCK_SH if shared else fcntl.LOCK_EX)
    try:
        yield
    finally:
        f.close()


def mem_available_gb():
    return int(re.search(r'MemAvailable:\s+(\d+)', open('/proc/meminfo').read()).group(1)) / 1048576



def build_signature(tree):
    """content hash of what goes onto the disk; per file hashes are cached by size and mtime"""
    files = [tree + '/build/boot/iso_esp.img']
    pk = tree + '/build/pack'
    files += [pk + '/' + n for n in sorted(os.listdir(pk))] if os.path.isdir(pk) else []
    dt = tree + '/tools/debugmode/tests'
    files += [dt + '/' + n for n in sorted(os.listdir(dt))] if os.path.isdir(dt) else []
    if not os.path.exists(files[0]):
        raise NotRun('no build at %s (build/boot/iso_esp.img)' % tree)
    os.makedirs(FAST, exist_ok=True)
    with lock('hash'):
        cf = FAST + '/hashes.json'
        try:
            known = json.load(open(cf))
        except (OSError, ValueError):
            known = {}
        h = hashlib.sha256(('rev%d %s %d%s' % (REV, MEM, SMP, os.environ.get('KTEST_FLAGS', ''))).encode())
        for f in files:
            st = os.stat(f)
            key = '%s %d %d' % (f, st.st_size, st.st_mtime_ns)
            if key not in known:
                known[key] = hashlib.sha256(open(f, 'rb').read()).hexdigest()
            h.update((os.path.basename(f) + known[key]).encode())
        for f in (QEMU, GOLD + '/laptop.img'):
            st = os.stat(f)
            h.update(('%d %d' % (st.st_size, st.st_mtime_ns)).encode())
        json.dump(known, open(cf + '.t', 'w'))
        os.replace(cf + '.t', cf)
    return h.hexdigest()[:16]


# disks

def overlay(path, backing, fmt='qcow2'):
    sh('qemu-img create -q -f qcow2 -F %s -b %s %s' % (fmt, backing, path))


@contextlib.contextmanager
def fatmount(img, ro=False):
    """the KURONO partition of a qcow2 overlay, mounted through qemu-nbd"""
    sh('modprobe nbd max_part=8', ok=True)
    held = None
    # 12 to 15 belong to the ext4 check of t_hot; copies of this file with a lock for each home begin at 0
    for i in list(range(11, -1, -1)):
        f = open('/tmp/.ktest-nbd%d.lock' % i, 'w')       # one lock for all homes on this pc
        try:
            fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            f.close()
            continue
        if not os.path.exists('/sys/block/nbd%d/pid' % i) and os.path.exists('/dev/nbd%d' % i):
            held = (i, f)
            break
        f.close()
    if not held:
        raise NotRun('no free nbd device')
    i, f = held
    dev, mnt, ours = '/dev/nbd%d' % i, tempfile.mkdtemp(prefix='m.', dir=FAST), False
    try:
        sh('qemu-nbd -f qcow2 --cache=unsafe --discard=unmap %s -c %s %s' % ('-r' if ro else '', dev, img))
        ours = True
        for _ in range(200):
            if os.path.exists(dev + 'p5'):
                break
            sh('partprobe ' + dev, ok=True)
            time.sleep(0.02)
        sh('mount -t vfat %s %sp5 %s' % ('-o ro' if ro else '', dev, mnt))
        try:
            yield mnt
        finally:
            sh('umount ' + mnt)
    finally:
        # only what we connected: this cut the disk of another run off in the middle of its writing
        if ours:
            sh('qemu-nbd -d ' + dev, ok=True)
        for _ in range(500 if ours else 0):
            if not os.path.exists('/sys/block/nbd%d/pid' % i):
                break
            time.sleep(0.01)
        os.rmdir(mnt)
        f.close()


def put_build(mnt, tree, work):
    """only the files that changed: the EFI and boot trees, and the pack files the partition has"""
    d = tempfile.mkdtemp(prefix='esp.', dir=work)
    n = 0
    sh('MTOOLS_SKIP_CHECK=1 mcopy -s -i %s/build/boot/iso_esp.img ::EFI ::boot %s/' % (tree, d))
    pairs = []
    for top in ('EFI', 'boot'):
        real = next((x for x in os.listdir(mnt) if x.lower() == top.lower()), top)
        for root, _, names in os.walk(d + '/' + top):
            rel = os.path.relpath(root, d + '/' + top)
            for name in names:
                pairs.append((root + '/' + name, os.path.normpath('%s/%s/%s/%s' % (mnt, real, rel, name))))
    pk = tree + '/build/pack'
    new = ('FFAVC.SO', 'FFAVU.SO', 'KLDSIM.ELF', 'KLDUVC.ELF', 'KCASTD.ELF', 'KCASTCLI.ELF', 'KPW.SO', 'EMOJI.PAK', 'FALLBK.PAK', 'NOTOEMJI.TTF')      # pack files younger than the gold disk
    pairs += [(pk + '/' + x, mnt + '/' + x) for x in os.listdir(pk) if x in new or os.path.exists(mnt + '/' + x)]
    dt = tree + '/tools/debugmode/tests'   # the tests of Debug Mode
    pairs += [(dt + '/' + x, mnt + '/DEBUG/' + x) for x in (os.listdir(dt) if os.path.isdir(dt) else [])]
    for src, dst in pairs:
        if os.path.exists(dst) and os.path.getsize(src) == os.path.getsize(dst) and filecmp.cmp(src, dst, shallow=False):
            continue
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        shutil.copyfile(src, dst)
        n += 1
    shutil.rmtree(d)
    return n


def put_flags(mnt, tree, flags, work):
    """KFLAGS.TXT for this start, and a fresh KBOOT.CFG so short boots do not add up to recovery"""
    k = work + '/kboot'
    sh('python3 %s/tools/kboot/mkkboot.py %s' % (tree, k))
    shutil.copyfile(k, mnt + '/KBOOT.CFG')
    open(mnt + '/KFLAGS.TXT', 'w').write('kurono.boot.nodecide=1 ' + (os.environ['KTEST_FLAGS'] + ' ' if os.environ.get('KTEST_FLAGS') else '') + flags + '\n')


def prepared_disk(tree, sig):
    """gold disk + this build, one per build"""
    d = '%s/%s' % (CACHE, sig)
    p = d + '/prep.qcow2'
    with lock('prep-' + sig):
        if not os.path.exists(p):
            os.makedirs(d, exist_ok=True)
            t = p + '.new'
            if os.path.exists(t):
                os.unlink(t)
            overlay(t, GOLD + '/laptop.img', 'raw')
            with fatmount(t) as m:
                put_build(m, tree, d)
            os.rename(t, p)
    return p


def grow_kfs(img, mb, drop_filler=True):
    """make KURONO.KFS in a qcow2 test disk mb MB, moving it to a free contiguous run and dropping
    FILLER.BIN. the old superblock stays inside a larger file: the first save grows the volume
    (KFS::BeginEdit takes the file size), so the old snapshot is kept as it is."""
    held = None
    for i in range(16):
        f = open('%s/.nbd%d.lock' % (FAST, i), 'w')
        try:
            fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            f.close(); continue
        if not os.path.exists('/sys/block/nbd%d/pid' % i) and os.path.exists('/dev/nbd%d' % i):
            held = (i, f); break
        f.close()
    if not held:
        raise NotRun('no free nbd device')
    i, f = held
    dev = '/dev/nbd%d' % i
    try:
        sh('qemu-nbd -f qcow2 --cache=unsafe --discard=unmap -c %s %s' % (dev, img))
        pdev = dev + 'p5'
        for _ in range(200):
            if os.path.exists(pdev):
                break
            sh('partprobe ' + dev, ok=True)
            time.sleep(0.02)
        if not os.path.exists(pdev):
            raise NotRun('no KURONO partition in ' + img)
        fd = os.open(pdev, os.O_RDWR)
        try:
            bs = os.pread(fd, 512, 0)
            bps, = struct.unpack_from('<H', bs, 11); spc = bs[13]
            rsv, = struct.unpack_from('<H', bs, 14); nf = bs[16]
            fatsz, = struct.unpack_from('<I', bs, 36); rootclus, = struct.unpack_from('<I', bs, 44)
            totsec, = struct.unpack_from('<I', bs, 32)
            if struct.unpack_from('<H', bs, 17)[0] != 0 or fatsz == 0:
                raise NotRun('not FAT32')
            clusbytes = bps * spc
            datastart = rsv + nf * fatsz
            nclus = (totsec - datastart) // spc
            fat_off = [(rsv + k * fatsz) * bps for k in range(nf)]
            fat = bytearray(os.pread(fd, fatsz * bps, fat_off[0]))
            if bytes(fat) != bytes(os.pread(fd, fatsz * bps, fat_off[1])):
                raise NotRun('FAT copies differ')
            def getf(c):
                return struct.unpack_from('<I', fat, c * 4)[0] & 0x0FFFFFFF
            def setf(c, v):
                struct.pack_into('<I', fat, c * 4, v & 0x0FFFFFFF)
            def chain(c):
                out, seen = [], set()
                while 2 <= c < 0x0FFFFFF8:
                    if c in seen or c >= 2 + nclus:
                        raise NotRun('bad cluster chain')
                    seen.add(c); out.append(c); c = getf(c)
                return out
            rch = chain(rootclus)
            root = b''.join(os.pread(fd, clusbytes, datastart * bps + (c - 2) * clusbytes) for c in rch)
            kfs, fill = None, None
            off, lfn = 0, []
            while off + 32 <= len(root):
                e = root[off:off + 32]
                if e[0] == 0:
                    break
                if e[0] == 0xE5:
                    lfn = []; off += 32; continue
                if e[11] == 0x0F:
                    lfn.append(off); off += 32; continue
                name = e[:11].decode('latin1')
                hi, = struct.unpack_from('<H', e, 20); lo, = struct.unpack_from('<H', e, 26)
                size, = struct.unpack_from('<I', e, 28)
                ent = {'off': off, 'name': name, 'clus': (hi << 16) | lo, 'size': size, 'lfn': lfn}
                if name == 'KURONO  KFS':
                    kfs = ent
                elif name == 'FILLER  BIN':
                    fill = ent
                lfn = []; off += 32
            if not kfs:
                raise NotRun('no KURONO.KFS in ' + img)
            kchain = chain(kfs['clus'])
            if kchain[-1] - kchain[0] + 1 != len(kchain):
                raise NotRun('KURONO.KFS is fragmented')
            new_len = (mb * 1048576) // clusbytes
            new_bytes = new_len * clusbytes
            if new_bytes < kfs['size']:
                raise NotRun('shrink not supported')
            for c in kchain:
                setf(c, 0)
            if drop_filler and fill:
                fchain = chain(fill['clus'])
                if fchain[-1] - fchain[0] + 1 != len(fchain):
                    raise NotRun('FILLER.BIN is fragmented')
                for c in fchain:
                    setf(c, 0)
            run, pick = 0, None
            for c in range(2, 2 + nclus):
                if getf(c) == 0:
                    run += 1
                    if run == new_len:
                        pick = c - new_len + 1; break
                else:
                    run = 0
            if pick is None:
                raise NotRun('no contiguous run of %d MB free on the test disk' % mb)
            old_off = datastart * bps + (kchain[0] - 2) * clusbytes
            new_off = datastart * bps + (pick - 2) * clusbytes
            if new_off < old_off + kfs['size'] and old_off < new_off + kfs['size']:
                raise NotRun('KFS move overlaps')
            left, pos = kfs['size'], 0
            while left > 0:
                n = min(4 << 20, left)
                b = os.pread(fd, n, old_off + pos)
                if len(b) != n or os.pwrite(fd, b, new_off + pos) != n:
                    raise NotRun('KFS copy failed')
                pos += n; left -= n
            for c in range(pick, pick + new_len - 1):
                setf(c, c + 1)
            setf(pick + new_len - 1, 0x0FFFFFFF)
            for o in fat_off:
                os.pwrite(fd, bytes(fat), o)
            freecnt, nextfree = 0, 0xFFFFFFFF
            for c in range(2, 2 + nclus):
                if getf(c) == 0:
                    freecnt += 1
                    if nextfree == 0xFFFFFFFF:
                        nextfree = c
            fsinfo_sec, = struct.unpack_from('<H', bs, 48)
            bk_sec, = struct.unpack_from('<H', bs, 50)
            for sec in {fsinfo_sec, (bk_sec + fsinfo_sec) if bk_sec and bk_sec + fsinfo_sec < totsec else 0}:
                if not sec or sec >= totsec:
                    continue
                fi = bytearray(os.pread(fd, 512, sec * bps))
                if struct.unpack_from('<I', fi, 0)[0] == 0x41615252 and struct.unpack_from('<I', fi, 484)[0] == 0x61417272:
                    struct.pack_into('<I', fi, 488, freecnt)
                    struct.pack_into('<I', fi, 492, nextfree)
                    os.pwrite(fd, bytes(fi), sec * bps)
            def edit_entry(o, clus, size):
                base = datastart * bps + (rch[o // clusbytes] - 2) * clusbytes
                d = bytearray(os.pread(fd, 32, base + (o % clusbytes)))
                struct.pack_into('<H', d, 20, (clus >> 16) & 0xFFFF)
                struct.pack_into('<H', d, 26, clus & 0xFFFF)
                struct.pack_into('<I', d, 28, size)
                os.pwrite(fd, bytes(d), base + (o % clusbytes))
            edit_entry(kfs['off'], pick, new_bytes)
            if drop_filler and fill:
                for o in fill['lfn'] + [fill['off']]:
                    base = datastart * bps + (rch[o // clusbytes] - 2) * clusbytes
                    os.pwrite(fd, b'\xe5', base + (o % clusbytes))
            os.fsync(fd)
        finally:
            os.close(fd)
    finally:
        sh('qemu-nbd -d ' + dev, ok=True)
        for _ in range(500):
            if not os.path.exists('/sys/block/nbd%d/pid' % i):
                break
            time.sleep(0.01)
        f.close()


def roomy_disk(tree, sig):
    """a copy of my disk with room for firefox: the 700 MB KURONO.KFS is moved and grown to 1400 MB,
    FILLER.BIN and the Debian image dropped, and the old snapshot kept as it is (the first save grows it). the
    firefox states and the call rigs share this disk and none of them starts a Linux guest."""
    d = '%s/%s' % (CACHE, sig)
    p = d + '/roomy.qcow2'
    with lock('roomy-' + sig):
        if os.path.exists(p):
            return p
        prep = prepared_disk(tree, sig)
        w = d + '/roomy.work'
        shutil.rmtree(w, ignore_errors=True)
        os.makedirs(w)
        overlay(w + '/disk.qcow2', prep)
        grow_kfs(w + '/disk.qcow2', 1400, True)
        with fatmount(w + '/disk.qcow2') as mnt:
            for f in ('DEBIAN.IMG',):
                if os.path.exists(mnt + '/' + f):
                    os.unlink(mnt + '/' + f)
            put_flags(mnt, tree, 'kurono.kui.open=terminal', w)
        os.rename(w + '/disk.qcow2', p)
        shutil.rmtree(w)
    return p


# the machine

KEYS = {' ': 'spc', '-': 'minus', '.': 'dot', '/': 'slash', '\n': 'ret', ';': 'semicolon', "'": 'apostrophe',
        ',': 'comma', '=': 'equal', '\\': 'backslash', '[': 'bracket_left', ']': 'bracket_right', '`': 'grave_accent', '\t': 'tab'}
SHIFTED = {':': 'semicolon', '_': 'minus', '>': 'dot', '<': 'comma', '|': 'backslash', '"': 'apostrophe', '&': '7', '?': 'slash',
           '@': '2', '$': '4', '(': '9', ')': '0', '!': '1', '#': '3', '%': '5', '^': '6', '*': '8', '+': 'equal',
           '{': 'bracket_left', '}': 'bracket_right', '~': 'grave_accent'}
# no way out to the internet, so a test never reaches the real server.
# 10.0.2.100 port WEB is the test pages on this PC. KTEST_NET=1 opens the network.
WEB = int(os.environ.get('KTEST_WEBPORT', '8317'))   # another clone's run may hold 8317
RELAY = os.path.dirname(os.path.realpath(__file__)) + '/relay.py'


def netdev(d):
    """this machine's network: the relay writes what was asked into d/relay.log"""
    if os.environ.get('KTEST_NET'):
        return 'user,id=n0'
    return 'user,id=n0,restrict=on,guestfwd=tcp:10.0.2.100:%d-cmd:python3 %s %d %s/relay.log' % (WEB, RELAY, WEB, d)


def state_extra(args, d):
    """a state's own qemu arguments; NETDEV stands for the test network"""
    return [netdev(d) if a == 'NETDEV' else a for a in args or []]


PANIC = r'KERNEL PANIC|PANIC!|RAWEXC|\[usrflt\]|\[ffault\]|RUST PANIC|mmlk\] BUG|\[runbits\] REPAIRED'


class Machine:
    def __init__(self, d, disk, vf, ram, share=False, incoming=False, wav=None, res='1280x800', prealloc=False, nonic=False, extra=None, audio=None, qemu=None, env=None, serial='kuronotest0', drive=None):
        os.makedirs(d, exist_ok=True)
        self.d, self.disk, self.vf, self.ram = d, disk, vf, ram
        self.log, self.qmp = d + '/serial.log', d + '/qmp'
        for f in (self.log, self.qmp):
            if os.path.exists(f):
                os.unlink(f)
        w, h = res.split('x')
        self.res = (int(w), int(h))
        audio = audio or os.environ.get('KTEST_AUDIO') or ('wav,id=a0,path=%s' % wav if wav else 'none,id=a0')
        c = [qemu or QEMU, '-L', '/usr/share/qemu', '-nodefaults', '-enable-kvm', '-machine', 'q35,memory-backend=ram,vmport=off',
             '-object', 'memory-backend-file,id=ram,size=%s,mem-path=%s,share=%s' % (MEM, ram, 'on' if share else 'off') + (',prealloc=on' if prealloc else ''),
             *os.environ.get('KTEST_QX', '').split(),
             '-cpu', 'host', '-smp', str(SMP), '-m', MEM, '-rtc', 'clock=vm',
             '-drive', 'if=pflash,format=raw,readonly=on,file=' + CODE, '-drive', 'if=pflash,format=raw,file=' + vf,
             '-device', 'qemu-xhci,id=xhci', '-device', 'usb-tablet,bus=xhci.0', '-device', 'usb-kbd,bus=xhci.0',
             '-drive', drive or 'if=none,id=d0,format=qcow2,file=%s,cache=unsafe,discard=unmap,detect-zeroes=unmap' % disk,
             '-device', 'nvme,serial=%s,drive=d0' % serial,
             '-device', 'VGA,vgamem_mb=64,xres=%s,yres=%s' % (w, h), '-display', 'none',
             *([] if nonic else ['-device', 'e1000,netdev=n0,romfile=', '-netdev', netdev(d)]),
             '-audiodev', audio, '-device', 'intel-hda', '-device', 'hda-duplex,audiodev=a0',
             '-serial', 'file:' + self.log, '-no-reboot', '-trace', 'enable=hid_kbd_queue_full', '-qmp', 'unix:%s,server=on,wait=off' % self.qmp]
        c += extra or []        # after the buses they plug into
        if incoming:
            c += ['-incoming', 'defer']
        self.err = d + '/qemu.err'
        self.p = subprocess.Popen(c, stdout=open(self.err, 'wb'), stderr=subprocess.STDOUT, env=dict(os.environ, **(env or {})))
        self.sock = None

    # qmp
    def cmd(self, name, args=None, timeout=20):
        if not self.sock:
            end = time.time() + 10
            while True:
                try:
                    s = socket.socket(socket.AF_UNIX)
                    s.connect(self.qmp)
                    break
                except OSError:
                    s.close()
                    if self.p.poll() is not None or time.time() > end:
                        raise NotRun('qemu did not start: ' + open(self.err, errors='replace').read()[-300:])
                    time.sleep(0.01)
            self.raw = s
            self.sock = s.makefile('rw')
            self.sock.readline()
            self.cmd('qmp_capabilities')
        self.raw.settimeout(timeout)
        try:
            self.sock.write(json.dumps({'execute': name, **({'arguments': args} if args else {})}) + '\n')
            self.sock.flush()
            while True:
                line = self.sock.readline()
                if not line:
                    raise Bad('qemu went away during ' + name)
                r = json.loads(line)
                if 'return' in r:
                    return r['return']
                if 'error' in r:
                    raise NotRun('%s: %s' % (name, r['error'].get('desc')))
        except socket.timeout:
            raise Bad('qemu does not answer ' + name)

    # serial log
    def text(self):
        try:
            return open(self.log, 'rb').read().decode('utf-8', 'replace').replace('\r', '')
        except OSError:
            return ''

    def wait(self, rx, t=5.0, after=0):
        """True as soon as the serial log (from offset `after`) matches"""
        end = time.time() + t
        while True:
            m = re.search(rx, self.text()[after:])
            if m:
                return m
            if time.time() > end or self.p.poll() is not None:
                return None
            time.sleep(0.02)

    def expect(self, rx, t=5.0, what=None, after=0):
        m = self.wait(rx, t, after)
        if not m:
            raise Bad(what or 'no "%s" in %.0f s' % (rx, t))
        return m

    def mark(self):
        return len(self.text())

    def last_words(self):
        """a stopped kernel writes its record after the first line of it: give it the time, then the log is whole"""
        end = time.time() + 8
        while time.time() < end and self.p.poll() is None and 'END KCRASH' not in self.text():
            time.sleep(0.2)

    def panics(self):
        return [l[:160] for l in self.text().split('\n') if re.search(PANIC, l)][:4]

    # input
    def key(self, *ks, hold=0.012):
        ev = lambda k, down: {'type': 'key', 'data': {'down': down, 'key': {'type': 'qcode', 'data': k}}}
        for k in ks:
            self.cmd('input-send-event', {'events': [ev(k, True)]})
        time.sleep(hold)
        for k in reversed(ks):
            self.cmd('input-send-event', {'events': [ev(k, False)]})
        time.sleep(hold)

    def type(self, text, gap=0.012):
        for ch in text:
            if ch in KEYS:
                self.key(KEYS[ch], hold=gap)
            elif ch in SHIFTED:
                self.key('shift', SHIFTED[ch], hold=gap)
            elif ch.isupper():
                self.key('shift', ch.lower(), hold=gap)
            else:
                self.key(ch, hold=gap)

    def move(self, x, y):
        w, h = self.res
        self.cmd('input-send-event', {'events': [
            {'type': 'abs', 'data': {'axis': 'x', 'value': int(x * 32767 / w)}},
            {'type': 'abs', 'data': {'axis': 'y', 'value': int(y * 32767 / h)}}]})

    def click(self, x, y, n=1):
        self.move(x, y)
        time.sleep(0.06)
        for _ in range(n):
            for down in (True, False):
                self.cmd('input-send-event', {'events': [{'type': 'btn', 'data': {'button': 'left', 'down': down}}]})
                time.sleep(0.04)

    def open_terminal(self, t):
        """double click the desktop icon. under load about 1 in 8 is not taken (old builds too): once more,
        and the table says so."""
        for attempt in (1, 2):
            mark = self.mark()
            self.click(51, 85, 2)
            if self.wait(r'ring-3 terminal start', 6, mark):
                if attempt == 2:
                    t.note += ' the first double click on the Terminal icon was not taken;'
                return
            time.sleep(1.0)
        raise Bad('no terminal after two double clicks')

    def scroll(self, down=True, n=1):
        b = 'wheel-down' if down else 'wheel-up'
        for _ in range(n):
            for d in (True, False):
                self.cmd('input-send-event', {'events': [{'type': 'btn', 'data': {'button': b, 'down': d}}]})
                time.sleep(0.015)

    # screen
    def screen(self):
        """(width, height, rgb bytes)"""
        p = self.d + '/screen.ppm'
        self.cmd('screendump', {'filename': p})
        f = open(p, 'rb')
        assert f.readline() == b'P6\n'
        w, h = map(int, f.readline().split())
        f.readline()
        return w, h, f.read()

    def snap(self, name='screen'):
        w, h, rgb = self.screen()
        rows = b''.join(b'\0' + rgb[y * w * 3:(y + 1) * w * 3] for y in range(h))
        chunk = lambda t, d: struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d))
        p = '%s/%s.png' % (self.d, name)
        open(p, 'wb').write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0)) +
                            chunk(b'IDAT', zlib.compress(rows, 1)) + chunk(b'IEND', b''))
        return p

    def region(self, x0, y0, x1, y1):
        """the pixels of a rectangle, to compare"""
        w, _, rgb = self.screen()
        return b''.join(rgb[(y * w + x0) * 3:(y * w + x1) * 3] for y in range(y0, y1, 2))

    def changed(self, box, before, t=3.0, share=0.02):
        """wait until more than `share` of the rectangle differs from `before`"""
        end = time.time() + t
        while True:
            now = self.region(*box)
            if now != before:
                n = sum(1 for i in range(0, len(now), 3 * 7) if now[i:i + 3] != before[i:i + 3])
                if n > share * len(range(0, len(now), 3 * 7)):
                    return now
            if time.time() > end:
                return None
            time.sleep(0.05)

    def private_mb(self):
        """memory only this machine holds (dirtied ram and qemu's own), and its share of the rest"""
        r = dict(re.findall(r'^(\w+):\s+(\d+) kB', open('/proc/%d/smaps_rollup' % self.p.pid).read(), re.M))
        return (int(r['Private_Dirty']) + int(r['Private_Clean'])) // 1024, int(r['Pss']) // 1024

    def kill(self):
        if self.p.poll() is None:
            self.p.kill()
            self.p.wait()
        if os.path.exists(self.qmp):
            os.unlink(self.qmp)


def wait_migration(m, t=60):
    end = time.time() + t
    while True:
        s = m.cmd('query-migrate')
        st = s.get('status')
        if st == 'completed':
            return s
        if st == 'failed' or m.p.poll() is not None:
            raise NotRun('migration failed: %s %s' % (s.get('error-desc'), open(m.err, errors='replace').read()[-300:]))
        if time.time() > end:
            raise NotRun('migration did not finish')
        time.sleep(0.01)


CAPS = {'capabilities': [{'capability': 'x-ignore-shared', 'state': True}]}


# freeze and restore

def asked(m):
    """did the guest ever ask the page server for anything? (the relay says so in qemu.err)"""
    try:
        t = open(m.d + '/relay.log', errors='replace').read().split('\n')
    except OSError:
        return 'no request from the guest reached the page server'
    return 'the guest made %d request(s), %d answered' % (sum(x.startswith('guest ') for x in t), sum(x.startswith('server ') for x in t))


def keep_failed(m, name):
    """a start that did not get there: log, screen and relay lines, and the machine itself when it still runs"""
    try:
        m.snap('screen')
    except Exception:
        pass
    return keep_bad(m, os.path.dirname(m.d) if '/cache/' in m.d else None, 'state-' + name, asked(m))


def freeze(tree, sig, name, state, say=print):
    """boot once, run the state's setup, stop, keep ram + device state + disk"""
    want = hashlib.sha256(json.dumps([state.get('flags', ''), state.get('files', []), state.get('ver', 1),
                                      state.get('settle', 4), state.get('room', 0), state.get('prealloc', 0)] + (['nonic'] if state.get('nonic') else []) + state.get('remove', []) + state.get('extra', [])).encode()).hexdigest()[:6]
    d = '%s/%s/%s-%s' % (CACHE, sig, name, want)
    with lock('state-%s-%s' % (sig, name)):
        if os.path.exists(d + '/meta.json'):
            return d
        if os.path.isdir('/mnt/c') and shutil.disk_usage('/mnt/c').free < 6 << 30:
            raise NotRun('under 6 GB free on C:, not freezing')
        t0 = time.time()
        prep = roomy_disk(tree, sig) if state.get('room') else prepared_disk(tree, sig)
        if os.path.isdir(d):
            shutil.rmtree(d)
        os.makedirs(d)
        overlay(d + '/disk.qcow2', prep)
        with fatmount(d + '/disk.qcow2') as mnt:
            put_flags(mnt, tree, state.get('flags', ''), d)
            for f in state.get('remove', []):   # room for a big file
                if os.path.exists(mnt + '/' + f):
                    os.unlink(mnt + '/' + f)
            for src, dst in state.get('files', []):
                if not os.path.exists(src):
                    raise NotRun('state %s needs %s' % (name, src))
                os.makedirs(os.path.dirname(mnt + '/' + dst), exist_ok=True)
                dpath = mnt + '/' + dst
                # same-size overwrite in place: a big guest image keeps its contiguous
                # clusters on the FAT root instead of a fragmented new chain
                if os.path.exists(dpath) and os.path.getsize(dpath) == os.path.getsize(src):
                    with open(src, 'rb') as fi, open(dpath, 'r+b') as fo:
                        while True:
                            b = fi.read(4 << 20)
                            if not b: break
                            fo.write(b)
                else:
                    shutil.copyfile(src, dpath)
        shutil.copyfile(GOLD + '/laptop.vars', d + '/vars')
        path5(d + '/vars')
        t1 = time.time()
        with vm_slot():
            m = Machine(d, d + '/disk.qcow2', d + '/vars', d + '/ram', share=True, nonic=state.get('nonic', False), extra=state_extra(state.get('extra'), d))
            try:
                boot_menu(m)
                m.expect(r'\[GUIProcess\] online', 90, 'desktop did not come up')
                if 'setup' in state:
                    state['setup'](m)
                time.sleep(state.get('settle', 4))
                bad = m.panics()
                if bad:
                    raise NotRun('panic before the freeze: ' + bad[0])
                t2 = time.time()
                m.snap('frozen')
                m.cmd('migrate-set-capabilities', CAPS)
                m.cmd('stop')
                for attempt in range(5):
                    m.cmd('migrate', {'uri': 'file:%s/dev.bin' % d})
                    try:
                        wait_migration(m)
                        break
                    except NotRun:
                        if attempt == 4:
                            raise
                        m.cmd('cont')
                        time.sleep(1)
                        m.cmd('stop')
                m.cmd('quit')
                m.p.wait(20)
            except Exception as e:
                where = keep_failed(m, name)
                raise NotRun('%s; %s [%s]' % (e, asked(m), where))
            finally:
                m.kill()
        shutil.copyfile(m.log, d + '/boot.log')
        sh('fallocate -d %s/ram' % d, ok=True)
        meta = {'nonic': state.get('nonic', False), 'extra': state.get('extra'), 'prealloc': state.get('prealloc', 0), 'disk_s': round(t1 - t0, 2), 'boot_s': round(t2 - t1, 2), 'freeze_s': round(time.time() - t2, 2),
                'log_len': os.path.getsize(m.log), 'dev_mb': os.path.getsize(d + '/dev.bin') >> 20,
                'ram_mb': os.stat(d + '/ram').st_blocks * 512 >> 20}
        json.dump(meta, open(d + '/meta.json', 'w'))
        say('froze %s: %s' % (name, meta))
    return d


def restore(statedir, rundir, wav=None):
    """a running machine from a frozen state, with its own disk overlay"""
    os.makedirs(rundir, exist_ok=True)
    disk, vf = rundir + '/disk.qcow2', rundir + '/vars'
    if os.path.exists(disk):
        os.unlink(disk)
    overlay(disk, statedir + '/disk.qcow2')
    shutil.copyfile(statedir + '/vars', vf)
    # a state that holds much memory (firefox: 1.3 GB) is copied in whole before it runs. faulting it in
    # page by page made the restored machine crawl for about 15 s: 0 to 6 pictures a second against 50.
    meta = json.load(open(statedir + '/meta.json'))
    m = Machine(rundir, disk, vf, statedir + '/ram', incoming=True, wav=wav, prealloc=meta.get('prealloc', 0), nonic=meta.get('nonic', False), extra=state_extra(meta.get('extra'), rundir))
    try:
        m.cmd('migrate-set-capabilities', CAPS)
        m.cmd('migrate-incoming', {'uri': 'file:%s/dev.bin' % statedir})
        wait_migration(m)
        m.cmd('cont')
    except BaseException:
        m.kill()
        raise
    return m


def cold_boot(m, disk=None, **other):
    """hard power off, then a start from the same disk (the firmware and loader run again)"""
    m.kill()
    vf = m.d + '/vars'
    path5(vf)
    n = Machine(m.d + '/again', disk or m.disk, vf, m.d + '/ram2', share=True, **other)
    boot_menu(n)
    return n


def term_cold(t):
    """the touchpad tests start cold: in a restored machine the pointer often stood still or the shell hung, on old
    and new kernels alike, while cold boots moved it 12 times of 12"""
    from states import _term
    t.cold()
    t.m.expect(r'\[GUIProcess\] online', 90, 'desktop did not come up')
    _term(t.m)


def boot_menu(m):
    """the firmware to our loader menu, then enter"""
    m.expect(r'command-line', 60, 'no boot menu')
    time.sleep(0.3)
    m.key('ret', hold=0.05)


def path5(vf):
    """BootNext = the KURONO partition's own loader"""
    #  a disk with other partition tables than the gold one's names them in KTEST_TABLES
    raw = open(os.environ.get('KTEST_TABLES') or GOLD + '/laptop.img', 'rb')
    raw.seek(1024 + 4 * 128)
    e = raw.read(128)
    guid = e[16:32]
    first, last = struct.unpack_from('<QQ', e, 32)
    fn = '\\EFI\\BOOT\\BOOTX64.EFI\0'.encode('utf-16-le')
    dp = struct.pack('<BBHIQQ', 4, 1, 42, 5, first, last - first + 1) + guid + bytes([2, 2]) + \
        struct.pack('<BBH', 4, 4, 4 + len(fn)) + fn + bytes([0x7f, 0xff, 4, 0])
    opt = struct.pack('<IH', 1, len(dp)) + 'Kurono test\0'.encode('utf-16-le') + dp
    j = vf + '.json'
    sh('virt-fw-vars -i %s --output-json %s' % (vf, j))
    have = json.load(open(j))
    order = next((bytes.fromhex(v['data']) for v in have['variables'] if v['name'] == 'BootOrder'), b'')
    sets = {'Boot00F0': opt, 'BootNext': struct.pack('<H', 0xF0), 'BootOrder': order.replace(b'\xf0\x00', b'') + struct.pack('<H', 0xF0)}
    g = '8be4df61-93ca-11d2-aa0d-00e098032b8c'
    have['variables'] = [v for v in have['variables'] if v['name'] not in sets] + \
        [{'name': k, 'guid': g, 'attr': 7, 'data': v.hex()} for k, v in sets.items()]
    json.dump(have, open(j, 'w'))
    sh('virt-fw-vars -i %s --set-json %s -o %s.t' % (vf, j, vf))
    os.replace(vf + '.t', vf)
    os.unlink(j)


@contextlib.contextmanager
def vm_slot(need_gb=None):
    """one of the eight machine slots every rig on this PC shares, and room in memory"""
    os.makedirs('$HOME/kw/runs', exist_ok=True)
    need = need_gb or 2.0
    end = time.time() + 900
    while True:
        if mem_available_gb() > need + 1.0:
            for i in range(8):
                f = open('$HOME/kw/runs/.vm.lock.%d' % i, 'w')
                try:
                    fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
                except OSError:
                    f.close()
                    continue
                try:
                    yield
                finally:
                    f.close()
                return
        if time.time() > end:
            raise NotRun('no machine slot or memory for 15 minutes')
        time.sleep(0.2)


def dropped_keys(m):
    """the test qemu says when its keyboard queue overflowed"""
    try:
        return open(m.err, errors='replace').read().count('hid_kbd_queue_full')
    except OSError:
        return 0


# disk use
# the pc's C: holds this and fills up: two builds at most, a few bad runs, 5 GB in all. a state that a running
# ktest uses is never touched (it holds a shared lock on its build).
LIMIT_GB, KEEP_BUILDS, KEEP_BAD = float(os.environ.get('KTEST_DISK_GB', '5')), 2, 5
_held = []


def use(sig):
    """this process is using the frozen states of this build until it ends"""
    os.makedirs('%s/%s' % (CACHE, sig), exist_ok=True)
    f = open('%s/%s/.use' % (CACHE, sig), 'a')
    fcntl.flock(f, fcntl.LOCK_SH)
    os.utime(f.name)
    _held.append(f)


def size_gb(path):
    n = 0
    for root, _, names in os.walk(path):
        for x in names:
            try:
                n += os.lstat(root + '/' + x).st_blocks * 512
            except OSError:
                pass
    return n / 1e9


def drop_build(sig):
    """remove one build's frozen states unless somebody uses them; disks a kept bad run stands on stay"""
    d = '%s/%s' % (CACHE, sig)
    f = open(d + '/.use', 'a')
    try:
        fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        f.close()
        return False
    pinned = any('/%s/' % sig in open(x, errors='replace').read() for x in
                 (BAD + '/' + b + '/meta.json' for b in (os.listdir(BAD) if os.path.isdir(BAD) else [])) if os.path.exists(x))
    if not pinned:
        shutil.rmtree(d, ignore_errors=True)
    else:
        for root, _, names in os.walk(d):
            for x in names:
                if x in ('ram', 'dev.bin', 'meta.json'):
                    os.unlink(root + '/' + x)
    f.close()
    return True


def alive(pid):
    return os.path.exists('/proc/%s' % pid)


def housekeeping(keep_sig=None):
    """at every start: leftovers of runs that are over, old builds, old bad runs, then the total"""
    with lock('house'):
        for x in os.listdir(RUNS) if os.path.isdir(RUNS) else []:
            pid = x.split('-')[0]
            if not (pid.isdigit() and alive(pid)):
                shutil.rmtree(RUNS + '/' + x, ignore_errors=True)
        bads = sorted(os.listdir(BAD), reverse=True) if os.path.isdir(BAD) else []
        for x in bads[KEEP_BAD:]:
            shutil.rmtree(BAD + '/' + x, ignore_errors=True)

        def builds():
            if not os.path.isdir(CACHE):
                return []
            when = lambda x: os.path.getmtime('%s/%s/.use' % (CACHE, x)) if os.path.exists('%s/%s/.use' % (CACHE, x)) else 0
            return sorted((x for x in os.listdir(CACHE) if x != keep_sig), key=when, reverse=True)
        for x in builds()[KEEP_BUILDS - 1:]:
            drop_build(x)
        bads = sorted(os.listdir(BAD)) if os.path.isdir(BAD) else []
        while size_gb(FAST) > LIMIT_GB and len(bads) > 1:
            shutil.rmtree(BAD + '/' + bads.pop(0), ignore_errors=True)
        for x in reversed(builds()):
            if size_gb(FAST) <= LIMIT_GB:
                break
            drop_build(x)



# bad runs are kept, frozen

BAD = FAST + '/bad'


def keep_bad(m, statedir, name, note):
    """freeze the bad machine itself (all its ram goes into the stream) with its log, screen and disk"""
    old = sorted(os.listdir(BAD), reverse=True) if os.path.isdir(BAD) else []
    for x in old[11:]:                                  # keep the newest dozen: each holds its ram
        shutil.rmtree(BAD + '/' + x, ignore_errors=True)
    d = '%s/%s-%s-%d' % (BAD, time.strftime('%m%d-%H%M%S'), name, m.p.pid)
    os.makedirs(d, exist_ok=True)
    try:
        if m.p.poll() is None:
            m.snap('screen')
            m.cmd('stop')
            m.cmd('migrate', {'uri': 'file:%s/dev.bin' % d})
            wait_migration(m)
            m.cmd('quit')
            m.p.wait(20)
    except Exception as e:
        note += ' (not frozen: %s)' % str(e)[:200]
    m.kill()
    for src, dst in ((m.log, 'serial.log'), (m.d + '/screen.png', 'screen.png'), (m.disk, 'disk.qcow2'), (m.vf, 'vars'), (m.err, 'qemu.err'), (m.d + '/relay.log', 'relay.log')):
        if os.path.exists(src):
            shutil.copyfile(src, d + '/' + dst)
    json.dump({'note': note, 'state': statedir, 'mem': MEM, 'smp': SMP}, open(d + '/meta.json', 'w'))
    return d


def open_bad(d, rundir=None):
    """a running copy of a kept bad machine; open it as often as wanted"""
    rundir = rundir or RUNS + '/open-' + os.path.basename(d)
    os.makedirs(rundir, exist_ok=True)
    meta = json.load(open(d + '/meta.json'))
    if (meta['mem'], meta['smp']) != (MEM, SMP):
        raise NotRun('set KTEST_MEM=%s KTEST_SMP=%d' % (meta['mem'], meta['smp']))
    for f in (rundir + '/disk.qcow2', rundir + '/ram'):
        if os.path.exists(f):
            os.unlink(f)
    overlay(rundir + '/disk.qcow2', d + '/disk.qcow2')
    shutil.copyfile(d + '/vars', rundir + '/vars')
    m = Machine(rundir, rundir + '/disk.qcow2', rundir + '/vars', rundir + '/ram', incoming=True)
    m.cmd('migrate-set-capabilities', CAPS)
    m.cmd('migrate-incoming', {'uri': 'file:%s/dev.bin' % d})
    wait_migration(m)
    m.cmd('cont')
    return m


def selftest(t, tag, seconds=90):
    """waits for a boot self test's line '[tag] PASS ...' or FAIL, also when it came before the freeze"""
    old = open(t.state + '/boot.log', errors='replace').read()
    if '[%s]' % tag not in old:
        t.m.expect(r'\[%s\] (PASS|FAIL)[^\n]*\n' % tag, seconds, 'the self test did not end')
    log = old + t.m.text()
    t.note = [l for l in log.split('\n') if '[%s]' % tag in l][0].split('] ')[-1].strip()
    if not t.note.startswith('PASS'):
        raise Bad(t.note + (', spurious job process' if 'spurious job process' in log else ''))
