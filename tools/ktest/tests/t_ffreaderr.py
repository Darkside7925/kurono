# a failed read of FFNEXT.TAR while firefox 153 is installed keeps 153, it does not fall back to 140.
import os, re, shutil, subprocess, time
import klib
from klib import Bad, NotRun
from states import NEXT, HAVE_NEXT, PORT
STATE = None
BUDGET = 300
ESR = os.environ.get('KTEST_FFESR', '$HOME/kw/ff/FIREFOX_ESR22.TAR')


def _boot(t, d, extra, want, tag):
    with klib.fatmount(d + '/disk.qcow2') as mnt:
        klib.put_flags(mnt, t.tree, 'kurono.fftrace=1 kurono.ken.enforce=0 kurono.gui.run=firefox+http://10.0.2.100:%d/prof.html?get%s' % (PORT, extra), d)
    for _ in range(300):
        if subprocess.run(['pgrep', '-f', 'qemu-nbd .*' + d + '/disk.qcow2'], stdout=subprocess.DEVNULL).returncode:
            break
        time.sleep(0.1)
    klib.path5(d + '/vars')
    klib.path5(d + '/disk.qcow2') if False else None
    m = klib.Machine(d, d + '/disk.qcow2', d + '/vars', d + '/ram', share=True)
    klib.boot_menu(m)
    r = m.wait(r'\[wl\] title [^\n]*kprof get ver=(\d+)', 150)
    if not r:
        log = m.text()
        m.kill()
        raise Bad('no page on %s (%s)' % (tag, log[-200:]))
    if r[1] != want:
        log = m.text()
        m.kill()
        raise Bad('%s: firefox %s started, not %s' % (tag, r[1], want))
    m.wait(r'never', 3)
    log = m.text()
    m.cmd('quit')
    m.p.wait(20)
    return log


def test(t):
    """a read error of FFNEXT.TAR keeps the installed 153 and launches it"""
    sig = klib.build_signature(t.tree)
    klib.use(sig)
    d = t.dir
    klib.overlay(d + '/disk.qcow2', klib.roomy_disk(t.tree, sig))
    if not HAVE_NEXT or not os.path.exists(ESR):
        raise NotRun('needs FFNEXT.TAR and the 140 package')
    with klib.fatmount(d + '/disk.qcow2') as mnt:
        shutil.copyfile(NEXT, mnt + '/FFNEXT.TAR')
        shutil.copyfile(ESR, mnt + '/FIREFOX.TAR')
    shutil.copyfile(klib.GOLD + '/laptop.vars', d + '/vars')
    t.state = '%s/%s/' % (klib.CACHE, sig)
    with klib.vm_slot():
        l1 = _boot(t, d, '', '153', 'first boot')
        if 'profile carried over' not in l1 and '[fftl] firefox 153' not in l1:
            raise Bad('153 did not start on the first boot')
        l2 = _boot(t, d, ' kurono.fftarreaderr=1', '153', 'read error boot')
    m = re.search(r'\[fftl\] firefox (\d+) profile (\S+)', l2)
    t.note = 'second boot: %s' % (m.group(0) if m else 'no version line')
    if not m or m.group(1) != '153':
        raise Bad('a read error replaced 153 with ' + t.note)
    if 'could not be read: keeping the installed package' not in l2:
        raise Bad('the read error was not reported: ' + t.note)
