# a new kernel file is tried once from a slot: it keeps a log of its own, and one without its driver table is refused
import os, re, shutil, sys, time
sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
import klib
from klib import Bad, NotRun
from t_hot import Hot


def test(t):
    """kos kernel install: no driver table = refused; a trial start logs to KTRIAL.LOG, and the kernel after it can show that"""
    efi = t.tree + '/build/boot/kurono_efi.efi'
    if not os.path.exists(efi):
        raise NotRun('no build/boot/kurono_efi.efi (make -C src ../build/boot/kurono_efi.efi)')
    t.m.kill()
    shutil.copyfile(t.m.d + '/vars', t.dir + '/vars.keep')
    e = open(efi, 'rb').read()
    bare = e.replace(b'KURONO-DRIVER-TABLE:yes', b'KURONO-DRIVER-TABLE:non')
    if bare == e:
        raise NotRun('the efi file has no table')
    with klib.fatmount(t.m.disk) as mnt:
        for n in ('ALPINE.IMG', 'DEBIAN.IMG'):          # room for the files and the slot
            if os.path.exists(mnt + '/' + n):
                os.unlink(mnt + '/' + n)
        open(mnt + '/NEWK.EFI', 'wb').write(e)
        open(mnt + '/BARE.EFI', 'wb').write(bare)
        f = open(mnt + '/KFLAGS.TXT').read()
        open(mnt + '/KFLAGS.TXT', 'w').write(f.replace('kurono.boot.nodecide=1 ', ''))

    def up():
        shutil.copyfile(t.dir + '/vars.keep', t.m.d + '/vars')       # each start looks for its own in the folder before
        t.cold()
        t.m.expect(r'ring-3 terminal start', 90, 'no terminal')
        time.sleep(3)
        h = Hot(t)
        h.shell()
        return h
    h = up()
    # a start that is cut off counts as failed, and after the third one recovery comes up
    t.m.expect(r'\[bootcfg\] desktop confirmed', 100, 'this start was never confirmed')
    out = h.sh('kos kernel install BARE.EFI', 60)
    if 'no driver table' not in out:
        raise Bad('a kernel without drivers was taken: ' + out[:200])
    out = h.sh('kos kernel install NEWK.EFI; sync', 90)
    if 'staged and verified' not in out:
        raise Bad('not staged: ' + out[:300])
    h = up()
    log = t.m.text()
    if not re.search(r'kurono\.boot\.slot=KSLOT[AB]\.EFI', log):
        raise Bad('the slot was not tried')
    if 'this kernel is on trial, logging to KTRIAL.LOG' not in log:
        raise Bad('the trial writes over the log of the old kernel')
    h = up()                         # switched off before it was proved: the old one starts
    if re.search(r'kurono\.boot\.slot=KSLOT[AB]\.EFI', t.m.text()):
        raise Bad('the unproved slot was started again')
    h.sh('kos kernel log >/dev/null', 60)
    n = h.sh('grep -c "this kernel is on trial" /home/user/.kurono/ktrial.log')
    if not n.strip() or n.strip() == '0':
        raise Bad('the log of the trial is gone: ' + n)


STATE, BUDGET = 'slot', 300
