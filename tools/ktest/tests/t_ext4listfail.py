# host test of the real ext4 driver: a directory block read error in the middle of a listing
import contextlib, fcntl, os, shutil, subprocess, time
import klib
from klib import Bad, NotRun
STATE = None
BUDGET = 300
HERE = os.path.dirname(os.path.realpath(__file__))
TREE = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))


def test(t):
    """Ext4::ListDir returns an error when a later directory block cannot be read"""
    d = t.dir
    binp = d + '/listfail'
    cmd = ['g++', '-std=c++17', '-ffreestanding', '-O2', '-Wall', '-Wextra', '-fno-exceptions', '-fno-rtti',
           '-mno-red-zone', '-I', TREE + '/src', '-c', TREE + '/src/linux/ext4.cpp', '-o', d + '/ext4.o']
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        raise NotRun('ext4.cpp did not compile: ' + r.stderr[-200:])
    subprocess.check_call(['g++', '-std=c++17', '-ffreestanding', '-O2', '-Wall', '-Wextra', '-fno-exceptions',
                           '-fno-rtti', '-I', TREE + '/src', '-c', TREE + '/tools/ext4host/stubs.cpp', '-o', d + '/stubs.o'])
    subprocess.check_call(['g++', '-std=c++17', '-O2', '-Wall', '-Wextra', '-fno-exceptions', '-fno-rtti',
                           '-I', TREE + '/src', '-c', TREE + '/tools/ext4host/listfail.cpp', '-o', d + '/listfail.o'])
    subprocess.check_call(['g++', d + '/listfail.o', d + '/ext4.o', d + '/stubs.o', '-o', binp])
    img = d + '/lf.img'
    subprocess.check_call(['truncate', '-s', '16M', img])
    subprocess.check_call(['mkfs.ext4', '-q', '-F', '-b', '4096', img])
    r = subprocess.run([binp, 'setup', img], capture_output=True, text=True)
    if r.returncode or 'LISTFAIL SETUP PASS' not in r.stdout:
        raise Bad('setup failed: ' + (r.stdout + r.stderr)[-300:])
    # the second directory block of /lf
    q = subprocess.run(['debugfs', '-R', 'bmap /lf 1', img], capture_output=True, text=True)
    lines = [x for x in q.stdout.split('\n') if x.strip()]
    try:
        blk = int(lines[-1].strip())
    except Exception:
        raise Bad('debugfs bmap /lf 1 gave %r' % (q.stdout[-200:]))
    if blk <= 0:
        raise Bad('no second block for /lf: %r' % q.stdout[-200:])
    r = subprocess.run([binp, 'check', img, str(blk * 4096)], capture_output=True, text=True)
    if r.returncode or 'LISTFAIL PASS' not in r.stdout:
        raise Bad((r.stdout + r.stderr).strip()[-400:])
    def bmap(path):
        q = subprocess.run(['debugfs', '-R', 'bmap %s 0' % path, img], capture_output=True, text=True)
        lines = [x for x in q.stdout.split('\n') if x.strip()]
        try:
            b = int(lines[-1].strip())
        except Exception:
            raise Bad('debugfs bmap %s gave %r' % (path, q.stdout[-200:]))
        if b <= 0:
            raise Bad('no block for %s: %r' % (path, q.stdout[-200:]))
        return b
    # a corrupt dirent rec_len (1) and a dirent naming a nonexistent inode: both must be errors
    cr = bmap('/cr') * 4096
    bi = bmap('/bi') * 4096
    with open(img, 'r+b') as f:
        f.seek(cr + 4); f.write(b'\x01\x00')
        f.seek(bi); f.write(b'\xff\xff\xff\x3f')
    for mode in ('corruptrec', 'badinode'):
        r = subprocess.run([binp, mode, img], capture_output=True, text=True)
        if r.returncode or 'LISTFAIL PASS' not in r.stdout:
            raise Bad('%s: %s' % (mode, (r.stdout + r.stderr).strip()[-400:]))
    t.note = 'block read, corrupt record and bad child inode all fail listing as errors'
    backup_check(t)

DATA_FEATURES = ('none,has_journal,ext_attr,resize_inode,dir_index,filetype,extent,64bit,flex_bg,'
                 'metadata_csum_seed,sparse_super,large_file,huge_file,dir_nlink,extra_isize,metadata_csum')


def _sh(cmd, ok=False):
    r = subprocess.run(cmd, shell=True, text=True, capture_output=True, errors='replace')
    if r.returncode and not ok:
        raise Bad('%s -> %d %s' % (cmd, r.returncode, (r.stdout + r.stderr)[-300:]))
    return r


@contextlib.contextmanager
def _nbd(img):
    klib.sh('modprobe nbd max_part=15', ok=True)
    held = None
    for i in range(16):
        f = open('%s/.nbd%d.lock' % (klib.FAST, i), 'w')
        try:
            fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            f.close(); continue
        if not os.path.exists('/sys/block/nbd%d/pid' % i) and os.path.exists('/dev/nbd%d' % i):
            held = (i, f); break
        f.close()
    if not held:
        raise Bad('no free nbd device')
    i, f = held
    dev = '/dev/nbd%d' % i
    try:
        klib.sh('qemu-nbd -f qcow2 --cache=unsafe %s -c %s' % (img, dev))
        time.sleep(0.2)
        yield dev
    finally:
        klib.sh('qemu-nbd -d ' + dev, ok=True)
        for _ in range(500):
            if not os.path.exists('/sys/block/nbd%d/pid' % i):
                break
            time.sleep(0.01)
        f.close()


def _wait_part(dev, part):
    for _ in range(200):
        if os.path.exists('%sp%d' % (dev, part)):
            return
        klib.sh('partprobe ' + dev, ok=True)
        time.sleep(0.05)
    raise Bad('partition p%d did not appear on %s' % (part, dev))


def _part_guid(dev, part):
    r = _sh('sgdisk -i %d %s' % (part, dev))
    for line in r.stdout.splitlines():
        if 'Partition unique GUID' in line:
            return line.split(':', 1)[1].strip().lower()
    raise Bad('no partition GUID for p%d' % part)


def _make_data_fs(path, mb, seed):
    shutil.rmtree(seed, ignore_errors=True)
    for d in ('home/user/Documents', 'home/user/Downloads', 'home/user/Desktop', 'home/user/Pictures',
              'home/user/Music', 'home/user/Videos', 'root', 'apps', 'opt', 'etc', 'var', 'srv'):
        os.makedirs(os.path.join(seed, d), exist_ok=True)
    open(os.path.join(seed, 'home/user/k'), 'w').write('keep')
    open(os.path.join(seed, 'home/user/c.mp4'), 'w').write('video')
    _sh('rm -f ' + path)
    _sh('truncate -s %dM %s' % (mb, path))
    _sh('%s -q -F -b 4096 -i 16384 -I 256 -L TESTDATA -J size=16 -E lazy_itable_init=0,lazy_journal_init=0 -O %s -d %s %s' %
        ('mkfs.ext4', DATA_FEATURES, seed, path))
    shutil.rmtree(seed, ignore_errors=True)
    r = _sh('e2fsck -fn ' + path, ok=True)
    if r.returncode != 0:
        raise Bad('new data image is not clean: ' + (r.stdout + r.stderr)[-300:])


def _boot_test(t, disk, flags, tag, timeout=150):
    d = t.dir + '/' + tag
    os.makedirs(d, exist_ok=True)
    shutil.copyfile(klib.GOLD + '/laptop.vars', d + '/vars')
    klib.path5(d + '/vars')
    with klib.vm_slot():
        m = klib.Machine(d, disk, d + '/vars', d + '/ram', share=True)
        try:
            klib.boot_menu(m)
            m.expect(r'\[kbtest\] ALL PASS', timeout, 'backup boot %s did not pass' % tag)
            m.cmd('system_powerdown')
            for _ in range(200):
                if m.p.poll() is not None:
                    break
                time.sleep(0.1)
            return m.text()
        finally:
            m.kill()


def backup_check(t):
    """a backup stops on a path >=255 and on a smaller replacement, and the plan lists skipped paths"""
    sig = klib.build_signature(TREE)
    klib.use(sig)
    prep = klib.prepared_disk(TREE, sig)
    disk = t.dir + '/disk.qcow2'
    klib.overlay(disk, prep)
    bak = t.dir + '/bak.img'
    data = t.dir + '/data.img'
    _sh('truncate -s 300M ' + bak)
    _sh('mkfs.fat -F 32 -n BACKUP ' + bak)
    _make_data_fs(data, 48, t.dir + '/seed')
    base = 'kurono.kui.open=terminal kurono.ken.enforce=0 kurono.ownlinux=0'
    spec1 = 'fillmb:/home/user/e:1+backup:nvme0n1/10+verify:nvme0n1/10+sleep:1'
    spec2 = 'dvdel:/home/user/e+expectfail:backup:nvme0n1/10+backup:nvme0n1/10:h+sleep:1'
    spec3 = 'dvdel:/home/user/k+expectfail:backup:nvme0n1/10+sleep:1'
    spec4 = 'restore:nvme0n1/10+dvget:/home/user/k:keep+sleep:1'
    with _nbd(disk) as dev:
        _wait_part(dev, 5)
        _sh('sgdisk -n 10:0:+300M -t 10:0700 -c 10:BACKUP -n 11:0:+48M -t 11:8300 -c 11:TESTDATA %s' % dev)
        time.sleep(0.2)
        klib.sh('partprobe ' + dev, ok=True)
        _wait_part(dev, 10); _wait_part(dev, 11)
        _sh('dd if=%s of=%sp10 bs=1M conv=notrunc status=none' % (bak, dev))
        _sh('dd if=%s of=%sp11 bs=1M conv=notrunc status=none' % (data, dev))
        guid = _part_guid(dev, 11)
        mnt = t.dir + '/p5'
        os.makedirs(mnt, exist_ok=True)
        klib.sh('mount -t vfat %sp5 %s' % (dev, mnt))
        try:
            for nm in ('KURONO.KFS', 'KURONO.OLD', 'HOMEIN.TAR', 'FILLER.BIN'):
                q = mnt + '/' + nm
                if os.path.exists(q):
                    os.unlink(q)
            klib.put_flags(mnt, TREE, base + ' kurono.backuptest=' + spec1, t.dir)
            open(mnt + '/DATAFS.CFG', 'w').write('fs=ext4\npart=%s\nstate=ready\njournal=1\n' % guid)
        finally:
            klib.sh('umount ' + mnt)
    log1 = _boot_test(t, disk, base, 'b1', 150)
    if 'Not in the backup: /home/user/c.mp4' not in log1:
        raise Bad('the plan does not show the skipped data-volume path: ' + log1[-800:])
    # boot 2: a shorter backup is refused, then the clear yes replaces the old one
    def set_spec(spec):
        with _nbd(disk) as dev:
            _wait_part(dev, 5)
            mnt = t.dir + '/p5s'
            os.makedirs(mnt, exist_ok=True)
            klib.sh('mount -t vfat %sp5 %s' % (dev, mnt))
            try:
                klib.put_flags(mnt, TREE, base + ' kurono.backuptest=' + spec, t.dir)
            finally:
                klib.sh('umount ' + mnt)
    set_spec(spec2)
    log2 = _boot_test(t, disk, base, 'b2', 150)
    if 'the new backup is smaller than the old one' not in log2:
        raise Bad('a shorter backup was not refused without the clear yes: ' + log2[-800:])
    if 'backup ok: Backed up' not in log2:
        raise Bad('the clear yes did not replace the old backup: ' + log2[-800:])
    longname = 'L' * 244
    with _nbd(disk) as dev:
        _wait_part(dev, 11)
        d2 = t.dir + '/data2.img'
        _sh('dd if=%sp11 of=%s bs=1M status=none' % (dev, d2))
        src = t.dir + '/longsrc'
        open(src, 'wb').write(b'L')
        r = subprocess.run(['debugfs', '-w', '-R', 'write %s /home/user/%s' % (src, longname), d2],
                           capture_output=True, text=True)
        if r.returncode:
            raise Bad('debugfs write long name: ' + (r.stdout + r.stderr)[-300:])
        r = subprocess.run(['e2fsck', '-fn', d2], capture_output=True, text=True)
        if r.returncode:
            subprocess.run(['e2fsck', '-fy', d2], capture_output=True, text=True)
        _sh('dd if=%s of=%sp11 bs=1M conv=notrunc status=none' % (d2, dev))
    set_spec(spec3)
    log3 = _boot_test(t, disk, base, 'b3', 150)
    if 'path too long' not in log3 or longname[:40] not in log3:
        raise Bad('the long path backup did not fail on that path: ' + log3[-800:])
    set_spec(spec4)
    log4 = _boot_test(t, disk, base, 'b4', 150)
    if 'dvget /home/user/k as expected' not in log4:
        raise Bad('the old complete backup did not restore k: ' + log4[-800:])
    t.note += '; backup stopped on a 255-byte path, refused a shorter one and showed skipped paths'
