# writable /mnt/<label> (klkl/LKL) and the Kurono data volume: append, truncate, seek, full disk,
# checksums, and e2fsck on both ext4 images after a clean shutdown.
import contextlib, fcntl, os, shutil, subprocess, tempfile, time
import klib
from klib import Bad
from states import PORT

STATE = None
BUDGET = 360
HERE = os.path.dirname(os.path.realpath(__file__))
DATA_FEATURES = ('none,has_journal,ext_attr,resize_inode,dir_index,filetype,extent,64bit,flex_bg,'
                 'metadata_csum_seed,sparse_super,large_file,huge_file,dir_nlink,extra_isize,metadata_csum')


def sh(cmd, ok=False):
    r = subprocess.run(cmd, shell=True, text=True, capture_output=True, errors='replace')
    if r.returncode and not ok:
        raise RuntimeError('%s -> %d %s' % (cmd, r.returncode, (r.stdout + r.stderr)[-400:]))
    return r


def client():
    out = HERE + '/../web/fileops'
    src = HERE + '/../data/fileops.c'
    if not os.path.exists(out) or os.path.getmtime(out) < os.path.getmtime(src):
        tmp = '%s.%d' % (out, os.getpid())
        subprocess.check_call(['musl-gcc', '-static', '-s', '-O2', '-o', tmp, src])
        os.replace(tmp, out)
    out = HERE + '/../web/klklold'
    src = HERE + '/../data/klklold.c'
    hdr = HERE + '/../../../src/linux/klkl_proto.h'
    if not os.path.exists(out) or os.path.getmtime(out) < max(os.path.getmtime(src), os.path.getmtime(hdr)):
        tmp = '%s.%d' % (out, os.getpid())
        subprocess.check_call(['musl-gcc', '-static', '-s', '-O2', '-I', HERE + '/../../../src/linux', '-o', tmp, src])
        os.replace(tmp, out)


@contextlib.contextmanager
def nbd_attach(img):
    klib.sh('modprobe nbd max_part=15', ok=True)
    held = None
    for i in range(16):
        f = open('%s/.nbd%d.lock' % (klib.FAST, i), 'w')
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


def wait_part(dev, part):
    for _ in range(200):
        if os.path.exists('%sp%d' % (dev, part)):
            return
        klib.sh('partprobe ' + dev, ok=True)
        time.sleep(0.05)
    raise Bad('partition p%d did not appear on %s' % (part, dev))


def part_guid(dev, part):
    r = sh('sgdisk -i %d %s' % (part, dev))
    for line in r.stdout.splitlines():
        if 'Partition unique GUID' in line:
            return line.split(':', 1)[1].strip().lower()
    raise Bad('no partition GUID for p%d' % part)


def make_fs(path, mb, label, data=False):
    sh('rm -f ' + path)
    sh('truncate -s %dM %s' % (mb, path))
    if data:
        seed = path + '.seed'
        shutil.rmtree(seed, ignore_errors=True)
        for d in ('home/user/Documents', 'home/user/Downloads', 'home/user/Desktop', 'home/user/Pictures',
                  'home/user/Music', 'home/user/Videos', 'root', 'apps', 'opt', 'etc', 'var', 'srv'):
            os.makedirs(os.path.join(seed, d), exist_ok=True)
        sh('%s -q -F -b 4096 -i 16384 -I 256 -L %s -J size=16 -E lazy_itable_init=0,lazy_journal_init=0 -O %s -d %s %s' %
           ('mkfs.ext4', label, DATA_FEATURES, seed, path))
        shutil.rmtree(seed, ignore_errors=True)
    else:
        sh('mkfs.ext4 -q -F -b 4096 -I 256 -L %s %s' % (label, path))
    r = sh('e2fsck -fn ' + path, ok=True)
    if r.returncode != 0:
        raise Bad('new %s image is not clean: %s' % (label, (r.stdout + r.stderr)[-300:]))


def test(t):
    """append, truncate, seek and a full disk on ram, the ext4 data volume and writable /mnt; e2fsck clean"""
    client()
    sig = klib.build_signature(t.tree)
    klib.use(sig)
    prep = klib.prepared_disk(t.tree, sig)
    disk = t.dir + '/disk.qcow2'
    klib.overlay(disk, prep)
    kl_img = t.dir + '/klkl.ext4'
    data_img = t.dir + '/data.ext4'
    make_fs(kl_img, 32, 'TESTKLKL', data=False)
    make_fs(data_img, 48, 'TESTDATA', data=True)
    flags = 'kurono.kui.open=terminal kurono.ken.enforce=0 kurono.ownlinux=0'
    with nbd_attach(disk) as dev:
        wait_part(dev, 5)
        sh('sgdisk -n 10:0:+32M -t 10:8300 -c 10:TESTKLKL -n 11:0:+48M -t 11:8300 -c 11:TESTDATA %s' % dev)
        time.sleep(0.2)
        klib.sh('partprobe ' + dev, ok=True)
        wait_part(dev, 10)
        wait_part(dev, 11)
        sh('dd if=%s of=%sp10 bs=1M conv=notrunc status=none' % (kl_img, dev))
        sh('dd if=%s of=%sp11 bs=1M conv=notrunc status=none' % (data_img, dev))
        guid = part_guid(dev, 11)
        mnt = t.dir + '/p5'
        os.makedirs(mnt, exist_ok=True)
        klib.sh('mount -t vfat %sp5 %s' % (dev, mnt))
        try:
            klib.put_flags(mnt, t.tree, flags, t.dir)
            open(mnt + '/DATAFS.CFG', 'w').write('fs=ext4\npart=%s\nstate=ready\njournal=1\n' % guid)
            shutil.copyfile(t.tree + '/build/pack/KLKL.ELF', mnt + '/KLKL.ELF')
        finally:
            klib.sh('umount ' + mnt)
    shutil.copyfile(klib.GOLD + '/laptop.vars', t.dir + '/vars')
    klib.path5(t.dir + '/vars')
    with klib.vm_slot():
        m = t.m = klib.Machine(t.dir, disk, t.dir + '/vars', t.dir + '/ram', share=True)
        try:
            klib.boot_menu(m)
            m.expect(r'ring-3 terminal start', 90, 'no terminal')
            time.sleep(2.0)
            m.type('k(){ "$@" 2>&1|sed s/^/@@/ >/dev/kmsg; echo @@end >/dev/kmsg; }\n')
            mark = m.mark()
            m.type('k echo ready\n')
            m.expect(r'@@ready', 15, 'shell did not answer', after=mark)
            m.expect(r'@@end', 15, 'shell did not finish the first command', after=mark)

            def k(cmd, tmo=120):
                mark = m.mark()
                m.type('k ' + cmd + '\n')
                m.expect(r'@@end', tmo, 'no end for: ' + cmd, after=mark)
                return m.text()[mark:]

            def fileops(dirpath, mode, tag):
                out = k("sh -c 'curl -s -o /tmp/fileops http://10.0.2.100:%d/fileops; chmod +x /tmp/fileops; /tmp/fileops %s %s %s >/tmp/fo.txt 2>&1; grep FAIL /tmp/fo.txt | head -n 3; echo pass=$(grep -c PASS /tmp/fo.txt); tail -n 1 /tmp/fo.txt'" % (PORT, dirpath, mode, tag), 120)
                bad = [l.split('@@', 1)[-1] for l in out.split('\n') if '@@FAIL' in l]
                if bad or '@@fileops done fail=0' not in out:
                    done = [l.split('@@', 1)[-1] for l in out.split('\n') if 'fileops done' in l]
                    raise Bad('%s %s: %s' % (dirpath, tag, '; '.join(bad)[:500] or '; '.join(done)[:200] or out[-300:]))

            fileops('/tmp', 'no', 'ramops')
            o = k("sh -c 'curl -s -o /tmp/klklold http://10.0.2.100:%d/klklold; chmod +x /tmp/klklold; /tmp/klklold >/tmp/ko.txt 2>&1; grep FAIL /tmp/ko.txt | head -n 2; cat /tmp/ko.txt'" % PORT, 30)
            if '@@PASS old klkl server refused' not in o or '@@FAIL' in o:
                raise Bad('an old klkl server was not refused: ' + o[-300:])
            fileops('/home/user', 'full', 'dataops')
            al = k('/kurono/linux/compat/bin/klkl allow TESTKLKL', 30)
            if 'error' in al.lower() or 'not allowed' in al.lower():
                raise Bad('klkl allow failed: ' + al[-300:])
            m.type('/kurono/linux/compat/bin/klkl mount TESTKLKL --rw >/tmp/klkl.log 2>&1 &\n')
            time.sleep(1.0)
            ok = False
            for _ in range(20):
                time.sleep(0.5)
                o = k("sh -c 'ls /mnt/TESTKLKL >/dev/null 2>&1 && echo yes || echo no'", 10)
                if '@@yes' in o:
                    ok = True
                    break
            if not ok:
                log = k('cat /tmp/klkl.log', 10)
                raise Bad('rw mount did not come up: ' + log[-400:])
            fileops('/mnt/TESTKLKL', 'full', 'klops')
            o = k("sh -c 'printf one > /mnt/TESTKLKL/sh.txt; printf two >> /mnt/TESTKLKL/sh.txt; wc -c < /mnt/TESTKLKL/sh.txt'", 20)
            if '@@6' not in o:
                raise Bad('shell append to /mnt failed: ' + o[-300:])
            k('/kurono/linux/compat/bin/klkl umount TESTKLKL', 40)
            k('sync', 40)
            m.cmd('system_powerdown')
            for _ in range(200):
                if m.p.poll() is not None:
                    break
                time.sleep(0.1)
        finally:
            m.kill()
    with nbd_attach(disk) as dev:
        wait_part(dev, 10)
        wait_part(dev, 11)
        outk = t.dir + '/after-klkl.ext4'
        outd = t.dir + '/after-data.ext4'
        sh('dd if=%sp10 of=%s bs=1M status=none' % (dev, outk))
        sh('dd if=%sp11 of=%s bs=1M status=none' % (dev, outd))
    for label, img, path in (('TESTKLKL', outk, '/klops.bin'), ('TESTDATA', outd, '/home/user/dataops.bin')):
        r = sh('e2fsck -fn ' + img, ok=True)
        if r.returncode != 0:
            raise Bad('e2fsck -fn %s rc=%d: %s' % (label, r.returncode, (r.stdout + r.stderr)[-400:]))
        r = sh('debugfs -R "cat %s" %s 2>/dev/null' % (path, img), ok=True)
        if r.stdout != 'new':
            raise Bad('%s %s content %r after unmount, expected new' % (label, path, r.stdout[-30:]))
    t.note = 'ram/data/klkl append, truncate, seek, full disk ok; e2fsck clean'
