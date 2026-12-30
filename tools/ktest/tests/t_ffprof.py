# a made-up profile over real restarts of one disk: 140 writes it, 153 takes a copy, 140 opens the original.
import os, re, shutil, subprocess, time
import klib
from klib import Bad, NotRun
from states import NEXT, HAVE_NEXT, PORT
STATE = None
BUDGET = 420
P = '/home/user/.mozilla/firefox/'
ESR = os.environ.get('KTEST_FFESR', '$HOME/kw/ff/FIREFOX_ESR22.TAR')   # the 140 package, the way back


def _sh(m, cmd, tag, t=30):
    mark = m.mark()
    m.type('%s 2>&1 | sed "s/^/@@%s /" >/dev/kmsg; echo @@%s-end >/dev/kmsg\n' % (cmd, tag, tag))
    m.expect(r'@@%s-end' % tag, t, 'no answer to ' + cmd, after=mark)
    return re.findall(r'@@%s ([^\n]*)' % tag, m.text()[mark:])


def _start(t, d, what, ver, then=(), pkg=None, dst='FFNEXT.TAR', extra_flags=''):
    """one boot: firefox on the page, its answer, a clean end, then commands in the terminal"""
    with klib.fatmount(d + '/disk.qcow2') as mnt:
        if pkg:
            shutil.copyfile(pkg, mnt + '/' + dst)
        klib.put_flags(mnt, t.tree, 'kurono.fftrace=1 kurono.ken.enforce=0 kurono.kui.open=terminal '
                       'kurono.gui.run=firefox+http://10.0.2.100:%d/prof.html?%s%s' % (PORT, what, extra_flags), d)
    for _ in range(300):               # qemu-nbd may still be writing the image's tables
        if subprocess.run(['pgrep', '-f', 'qemu-nbd .*' + d + '/disk.qcow2'], stdout=subprocess.DEVNULL).returncode:
            break
        time.sleep(0.1)
    klib.path5(d + '/vars')            # holds for one start only
    m = t.m = klib.Machine(d, d + '/disk.qcow2', d + '/vars', d + '/ram', share=True)
    klib.boot_menu(m)
    r = m.wait(r'\[wl\] title [^\n]*kprof %s ver=(\d+) cookie=(\d) ls=(\d) idb=(\d)' % what, 150)
    if not r:
        raise Bad('no page from firefox %s (%s)' % (ver, what))
    if r[1] != ver:
        raise Bad('firefox %s started, not %s' % (r[1], ver))
    if r.groups()[1:] != ('1', '1', '1'):
        raise Bad('firefox %s (%s): cookie %s, local storage %s, database %s' % ((ver, what) + r.groups()[1:]))
    m.wait(r'never', 5)               # the databases are written a little later
    ff = re.findall(r'\[LinuxSyscall\] Created process: firefox pid=(\d+)', m.text())
    if not ff:
        raise Bad('no firefox pid in the log')
    mark = m.mark()
    m.click(150, 600)                  # the terminal lies in front of the middle of the page
    m.wait(r'never', 1)
    m.key('ctrl', 'q', hold=0.05)
    m.expect(r'\[LinuxSyscall\] Process exited: 0 pid=%s\b' % ff[0], 40, 'firefox did not end', after=mark)
    m.wait(r'never', 3)
    m.wait(r'never', 2)
    m.click(640, 400)
    out = [_sh(m, 'cd %skurono.default && find . -type f -exec md5sum {} \\; | sort | md5sum' % P, 'sum')] + [_sh(m, c, 'cmd') for c in then]
    _sh(m, 'sync', 'sync')             # waits for the save, or for nothing to save
    m.wait(r'never', 2)
    log = m.text()
    m.cmd('quit')
    m.p.wait(20)
    return log, out


def test(t):
    """a profile of 140 goes over to 153, stays as it was, and 140 still opens it, each after a restart"""
    sig = klib.build_signature(t.tree)
    klib.use(sig)
    d = t.dir
    klib.overlay(d + '/disk.qcow2', klib.roomy_disk(t.tree, sig))
    if not os.path.exists(ESR):
        raise NotRun('no 140 package at ' + ESR)
    with klib.fatmount(d + '/disk.qcow2') as mnt:
        for f in ('FILLER.BIN', 'DEBIAN.IMG'):        # room for the packages and the copies
            if os.path.exists(mnt + '/' + f):
                os.unlink(mnt + '/' + f)
        with open(NEXT, 'rb') as a, open(mnt + '/FFNEXT.TAR', 'wb') as b:
            b.write(a.read(100 << 20))                               # a cut short package first: 140 has to start
    shutil.copyfile(klib.GOLD + '/laptop.vars', d + '/vars')
    t.state = '%s/%s/' % (klib.CACHE, sig)
    with klib.vm_slot():
        log, (s1,) = _start(t, d, 'set', '140')
        if 'FFNEXT.TAR is cut short' not in log and 'FFNEXT.TAR does not match its pinned' not in log:
            raise Bad('the cut short package was not noticed')
        if not s1 or any('d41d8cd98f00b204e9800998ecf8427e' in x for x in s1):
            raise Bad('the profile had no files: %r' % (s1,))
        log, (s2,) = _start(t, d, 'get', '153', pkg=NEXT)                 # nobody asked for it: it is the default
        c = re.search(r'profile carried over from \S+ files=(\d+) kb=(\d+) ms=(\d+)', log)
        if not c:
            raise Bad('the profile was not carried over')
        log, rest = _start(t, d, 'get', '153', ['kcmd firefox use 140'])
        s3, cmd = rest[0], rest[1:]
        if 'profile carried over' in log:
            raise Bad('the second start copied the profile again')
        if not s1 or s1 != s2 or s1 != s3:
            raise Bad('153 changed the old profile: %s %s %s' % (s1, s2, s3))
        if not any('140 from the next start' in x for x in cmd[0]):
            raise Bad('firefox use 140 did not take: %r' % (cmd,))
        log, rest = _start(t, d, 'get', '140', ['kcmd firefox use 153'], pkg=ESR, dst='FIREFOX.TAR')    # FFNEXT.TAR is still there: the choice wins
        if '153 from the next start' not in (rest[1][0] if rest[1] else ''):
            raise Bad('firefox use 153 did not take: %r' % (rest[1:],))
        log, _ = _start(t, d, 'get', '140', extra_flags=' kurono.firefox=esr')   # the boot flag wins over ui.conf
    t.note = '%s files, %s kb copied in %s ms; the original unchanged; 140, 153, 153, 140, 140 with the esr flag found cookie, local storage, database' % c.groups()


TESTS = {'ffprof': test} if HAVE_NEXT else {}
