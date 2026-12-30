# a disk served by a linux driver container (virtio-blk in qemu): a read that answers late, requests at the same
# time, long ones, and the flush. what counts is what is on the disk afterwards.
import os, shutil, time
import klib
from klib import Bad, NotRun
from states import _term
STATE = None
BUDGET = {'klddisk': 150}
SEC, MB = 512, 1 << 20
FLAGS = 'kurono.kui.open=terminal kurono.ken.enforce=0 kurono.kld=auto kurono.kld.take=1af4:1042 kurono.kld.iommu=0'


def block(tag, n):
    return b''.join(('%s %08d ' % (tag, i)).encode().ljust(SEC, b'.') for i in range(n // SEC))


def start(t):
    sig = klib.build_signature(t.tree)
    klib.use(sig)
    base = klib.prepared_disk(t.tree, sig)
    d = t.dir
    elf = t.tree + '/build/pack/KLDVBLK.ELF'
    if not os.path.exists(elf):
        raise NotRun('no KLDVBLK.ELF in the build')
    klib.overlay(d + '/disk.qcow2', base)
    with klib.fatmount(d + '/disk.qcow2') as mnt:
        klib.put_flags(mnt, t.tree, FLAGS, d)
        shutil.copyfile(elf, mnt + '/KLDVBLK.ELF')
    shutil.copyfile(klib.GOLD + '/laptop.vars', d + '/vars')
    klib.path5(d + '/vars')
    t.state = '%s/%s/' % (klib.CACHE, sig)
    img = d + '/vb.img'
    open(img, 'wb').write(block('old', 16 * MB))
    # reads: 64 KB go through at once, the next 64 KB wait until the bucket is empty again, about 4.7 s
    extra = ['-drive', 'if=none,id=vb0,format=raw,file=%s,cache=none,throttling.bps-read=%s' % (img, os.environ.get('KTEST_BPS', '14000')),
             '-device', 'virtio-blk-pci,id=vblk,drive=vb0,disable-legacy=on,iommu_platform=on']
    # a program that waits for the container keeps its cpu, so two of them on the two program cpus of a machine
    # with 4 leave none for the container (known limit)
    was, klib.SMP = klib.SMP, 6
    t.m = klib.Machine(d, d + '/disk.qcow2', d + '/vars', d + '/ram', share=True, extra=extra)
    klib.SMP = was
    klib.boot_menu(t.m)
    t.m.expect(r'\[klddisk\] kernel disk = kld0', 90, 'the container did not bring its disk')
    _term(t.m)
    return img


def run(t, cmd, name, secs=60):
    mark = t.m.mark()
    t.m.type('%s; echo %s $? > /dev/kmsg\n' % (cmd, name))
    r = t.m.expect(r'\[kmsg\][^\n]*%s (\d+)' % name, secs, name + ' did not end', after=mark)
    return int(r.group(1))


def test(t):
    """a late answer never lands in the next write, and fsync reaches the disk"""
    with klib.vm_slot():
        img = start(t)
        m = t.m
        slow = lambda bps: m.cmd('block_set_io_throttle', {'device': 'vb0', 'bps': 0, 'bps_wr': 0, 'iops': 0, 'iops_rd': 0, 'iops_wr': 0,
                                                          'bps_rd': bps})
        run(t, 'yes new-data-of-the-write | head -c 65536 > /tmp/w; yes second | head -c 262144 > /tmp/w2', 'made')
        time.sleep(6)                                        # the bucket of the start is empty
        # 1. a fast read, a read that comes after its caller gave up, and a write right behind it
        rc = run(t, 'dd if=/dev/kld0 of=/dev/null bs=64k count=1 2>/dev/null; dd if=/dev/kld0 of=/dev/null bs=64k skip=16 count=1 2>/dev/null; '
                    'dd if=/tmp/w of=/dev/kld0 bs=64k seek=32 count=1 conv=notrunc 2>/dev/null', 'late')
        slow(0)
        time.sleep(6)
        want = (b'new-data-of-the-write\n' * 4000)[:65536]
        have = open(img, 'rb').read()
        got = have[32 * 65536:33 * 65536]
        if rc == 0 and got != want:
            raise Bad('the write said it was done, on the disk is: %r' % got[:24])
        t.note += ' late read: write said %d and the disk holds %s' % (rc, 'it' if got == want else 'the old data')
        # 2. two programs at once, 3. one request over 64 KB
        a = run(t, '(dd if=/dev/kld0 of=/tmp/r1 bs=64k count=64 2>/dev/null; echo r1 $? > /dev/kmsg) & dd if=/dev/kld0 of=/tmp/r2 bs=64k count=64 2>/dev/null; x=$?; wait; '
                   'cmp /tmp/r1 /tmp/r2 && test $x = 0 && test $(stat -c %s /tmp/r1) = 4194304', 'both')
        if a:
            raise Bad('two readers at the same time: an i/o error')
        if run(t, 'dd if=/tmp/w2 of=/dev/kld0 bs=256k seek=20 count=1 conv=notrunc 2>/dev/null && dd if=/dev/kld0 of=/tmp/r3 bs=256k skip=20 count=1 2>/dev/null && cmp /tmp/r3 /tmp/w2', 'long'):
            raise Bad('a request of 256 KB failed')
        # 4. fsync of the device reaches the disk
        def flushes():
            for b in m.cmd('query-blockstats'):
                if b.get('qdev', '').find('vblk') >= 0 or b.get('device') == 'vb0':
                    return b['stats']['flush_operations']
            raise NotRun('no block statistics')
        n = flushes()
        run(t, 'dd if=/tmp/w of=/dev/kld0 bs=64k seek=40 count=1 conv=notrunc,fsync 2>/dev/null', 'sync')
        time.sleep(0.5)
        if flushes() == n:
            raise Bad('fsync came back, the disk was never told to write its cache')
        t.note += ', two readers, 256 KB and fsync ok'


TESTS = {'klddisk': test}
