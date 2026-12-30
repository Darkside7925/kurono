# disks that fail: one bad sector may cost that read, nothing else. qemu's blkdebug makes the sector bad.
import fcntl, os, shutil, struct
import klib
from klib import Bad, NotRun
from states import _term
STATE = None
FAULTS_HANDLED = 'any'
BUDGET = {'sata_badsector': 120, 'nvme_badsector': 120}
FLAGS = 'kurono.kui.open=terminal kurono.ken.enforce=0'


def conf(path, sector):
    open(path, 'w').write('[inject-error]\nevent = "none"\niotype = "read"\nerrno = "5"\nsector = "%d"\n' % sector)
    return path


def begin(t):
    sig = klib.build_signature(t.tree)
    klib.use(sig)
    d = t.dir
    klib.overlay(d + '/disk.qcow2', klib.prepared_disk(t.tree, sig))
    shutil.copyfile(klib.GOLD + '/laptop.vars', d + '/vars')
    klib.path5(d + '/vars')
    t.state = '%s/%s/' % (klib.CACHE, sig)
    return d


def run(t, cmd, name, secs=40):
    mark = t.m.mark()
    t.m.type('%s; echo %s $? > /dev/kmsg\n' % (cmd, name))
    r = t.m.expect(r'\[kmsg\][^\n]*%s (\d+)' % name, secs, name + ' did not end', after=mark)
    return int(r.group(1))


def sata(t):
    """after a read of a bad sector the rest of a sata disk still works"""
    d = begin(t)
    with klib.fatmount(d + '/disk.qcow2') as mnt:
        klib.put_flags(mnt, t.tree, FLAGS, d)
    img = d + '/sata.img'
    with open(img, 'wb') as f:
        for i in range(32768):
            f.write((b'%08d ' % i).ljust(512, b'.'))
    extra = ['-drive', 'if=none,id=sd0,driver=blkdebug,config=%s,image.driver=raw,image.file.filename=%s' % (conf(d + '/bad.conf', 8000), img),
             '-device', 'ide-hd,bus=ide.0,drive=sd0,rerror=report,werror=report']
    with klib.vm_slot():
        t.m = klib.Machine(d, d + '/disk.qcow2', d + '/vars', d + '/ram', share=True, extra=extra)
        klib.boot_menu(t.m)
        t.m.expect(r'\[ahci\] [^\n]*disk\(s\) online', 60, 'no sata disk')
        _term(t.m)
        good = 'dd if=/dev/sda of=/tmp/s bs=512 skip=%d count=1 2>/dev/null && grep -q %08d /tmp/s'
        if run(t, good % (100, 100), 'before'):
            raise NotRun('the disk cannot be read at all')
        if run(t, 'dd if=/dev/sda of=/dev/null bs=512 skip=8000 count=1 2>/dev/null', 'bad') == 0:
            raise NotRun('the bad sector was read')
        rc = [run(t, good % (n, n), 'after%d' % n) for n in (101, 9000, 30000)]
        wr = run(t, 'dd if=/tmp/s of=/dev/sda bs=512 seek=20000 count=1 conv=notrunc,fsync 2>/dev/null', 'write')
        if any(rc) or wr:
            raise Bad('after one bad sector: reads %s, write %d' % (rc, wr))
        if b'%08d' % 30000 not in open(img, 'rb').read()[20000 * 512:20001 * 512]:
            raise Bad('the write is not on the disk')
        t.note += ' one bad sector: that read fails, three others and a write work'


def nvme(t):
    """a transfer of many commands with one bad sector comes back when none of them moves data any more"""
    d = begin(t)
    with klib.fatmount(d + '/disk.qcow2') as mnt:
        klib.put_flags(mnt, t.tree, FLAGS, d)
        f = open(mnt + '/GIT.ELF', 'rb')
        bs = struct.unpack('i', fcntl.ioctl(f, 2, struct.pack('i', 0)))[0]                    # FIGETBSZ, FIBMAP
        at = struct.unpack('i', fcntl.ioctl(f, 1, struct.pack('i', (1 << 20) // bs)))[0]
        f.close()
    if not at:
        raise NotRun('no place for GIT.ELF')
    bad = conf(d + '/bad.conf', (klib.P5 + at * bs) // 512)
    with klib.vm_slot():
        t.m = klib.Machine(d, d + '/disk.qcow2', d + '/vars', d + '/ram', share=True, extra=['-global', 'nvme.mdts=1'],
                           drive='if=none,id=d0,driver=blkdebug,config=%s,image.driver=qcow2,image.file.filename=%s' % (bad, d + '/disk.qcow2'))
        klib.boot_menu(t.m)
        _term(t.m)
        mark = t.m.mark()
        if run(t, 'cat /usr/bin/git > /dev/null', 'git') == 0:
            raise NotRun('the bad sector was read')
        run(t, 'cat /usr/bin/curl > /dev/null; ls / > /dev/null; cat /usr/bin/bash > /dev/null', 'more')
        log = t.m.text()[mark:]
        if 'batch cmd ERR' not in log:
            raise NotRun('the error did not come in a batch')
        n = log.count('consumed a late completion')
        if n:
            raise Bad('%d commands were still moving data when the failed read had come back' % n)
        t.note += ' the failed transfer left nothing behind'


TESTS = {'sata_badsector': sata, 'nvme_badsector': nvme}
