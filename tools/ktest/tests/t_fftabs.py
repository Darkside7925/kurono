# web pages in their own processes on 153: memory with 1, 5 and 15 tabs against 140, and a content process crash.
import os, re, shutil, time
import klib
from klib import Bad, NotRun
from states import NEXT, HAVE_NEXT, PORT
STATE = None
BUDGET = 300


def _overlay(path, backing):
    klib.sh('qemu-img create -q -f qcow2 -F qcow2 -b %s %s' % (backing, path))


def _boot(tree, d, base, ver, page='tabs.html?mb=16', extra=''):
    disk = d + '/disk_%s.qcow2' % ver
    _overlay(disk, base)
    with klib.fatmount(disk) as mnt:
        fl = 'kurono.fftrace=1 kurono.kmemx=1 kurono.ken.enforce=0 kurono.gui.run=firefox+http://10.0.2.100:%d/%s' % (PORT, page)
        if ver == '140':
            fl += ' kurono.firefox=esr'
        if extra:
            fl += ' ' + extra
        klib.put_flags(mnt, tree, fl, d)
    vf = d + '/vars_%s' % ver
    shutil.copyfile(klib.GOLD + '/laptop.vars', vf)
    klib.path5(vf)
    m = klib.Machine(d + '/m_' + ver, disk, vf, d + '/ram_' + ver, share=True)
    klib.boot_menu(m)
    return m


def _titles(m):
    return [(int(a), int(b)) for a, b in re.findall(r'\[wl\] title [^\n]*ktabs ver=(\d+) ready=(\d+)', m.text())]


def _wait_ready(m, want, timeout=60):
    end = time.time() + timeout
    while time.time() < end:
        ts = _titles(m)
        if ts and max(b for a, b in ts) >= want:
            return True
        time.sleep(0.25)
    return False


def _next_mem(m, after, timeout=40):
    rx = r'\[kmxstat\][^\n]*pmm_used_mb=(\d+) pmm_free_mb=(\d+)\n'
    end = time.time() + timeout
    while time.time() < end:
        txt = m.text()
        ms = list(re.finditer(rx, txt[after:]))
        if ms:
            r = ms[-1]
            procs = len(re.findall(r'Created process: firefox pid=', txt))
            return {'used': int(r.group(1)), 'free': int(r.group(2)), 'procs': procs, 'at': after + r.end()}
        time.sleep(0.2)
    raise Bad('no kmxstat line')


def _open_tabs(m, target):
    now = max([b for a, b in _titles(m)] or [0])
    while now < target:
        m.click(640, 450)
        end = time.time() + 45
        got = False
        while time.time() < end:
            ts = _titles(m)
            n = max([b for a, b in ts] or [0])
            if n > now:
                now = n; got = True; break
            time.sleep(0.25)
        if not got:
            raise Bad('a click did not open a tab (ready stayed %d of %d)' % (now, target))


def _measure_once(t, ver, crash=False):
    d = t.dir
    sig = klib.build_signature(t.tree)
    klib.use(sig)
    base = d + '/base.qcow2'
    if not os.path.exists(base):
        _overlay(base, klib.roomy_disk(t.tree, sig))
        with klib.fatmount(base) as mnt:
            if not HAVE_NEXT:
                raise NotRun('no FFNEXT.TAR')
            for f in ('FILLER.BIN', 'DEBIAN.IMG'):
                if os.path.exists(mnt + '/' + f):
                    os.unlink(mnt + '/' + f)
            shutil.copyfile(NEXT, mnt + '/FFNEXT.TAR')
    m = _boot(t.tree, d, base, ver)
    try:
        wantv = '140' if ver == '140' else '153'
        if not _wait_ready(m, 1, 120):
            raise Bad('the page did not open for ' + ver)
        ts = _titles(m)
        if not ts or str(ts[-1][0]) != wantv:
            raise Bad('firefox %s started, not %s' % (ts[-1][0] if ts else '?', wantv))
        m.wait(r'never', 3)
        res = {}
        res[1] = _next_mem(m, m.mark())
        for n in (5, 15):
            _open_tabs(m, n)
            mark = m.mark()
            m.wait(r'never', 1)
            res[n] = _next_mem(m, mark)
        return m, res
    except BaseException:
        m.kill()
        raise


def _one(t, ver):
    m, res = _measure_once(t, ver)
    try:
        t.note = '%s: 1 tab used %d MB free %d procs %d; 5 tabs used %d MB free %d procs %d; 15 tabs used %d MB free %d procs %d' % (
            ver, res[1]['used'], res[1]['free'], res[1]['procs'],
            res[5]['used'], res[5]['free'], res[5]['procs'],
            res[15]['used'], res[15]['free'], res[15]['procs'])
        if res[5]['used'] < res[1]['used'] or res[15]['used'] < res[1]['used']:
            raise Bad('used memory fell with more tabs: ' + t.note)
        if ver == '153' and 'tn=Web Content' not in m.text():
            raise Bad('no content process: ' + t.note)
    finally:
        m.kill()


def ff_tabs_140(t):
    """memory with 1, 5 and 15 tabs on 140"""
    _one(t, '140')


def ff_tabs_153(t):
    """memory with 1, 5 and 15 tabs on 153 (pages in content processes)"""
    _one(t, '153')



def ff_tabs_crash(t):
    """a content process that dies does not take Firefox with it"""
    d = t.dir
    sig = klib.build_signature(t.tree)
    klib.use(sig)
    base = d + '/base.qcow2'
    if not os.path.exists(base):
        _overlay(base, klib.roomy_disk(t.tree, sig))
        with klib.fatmount(base) as mnt:
            if not HAVE_NEXT:
                raise NotRun('no FFNEXT.TAR')
            for f in ('FILLER.BIN', 'DEBIAN.IMG'):
                if os.path.exists(mnt + '/' + f):
                    os.unlink(mnt + '/' + f)
            shutil.copyfile(NEXT, mnt + '/FFNEXT.TAR')
    m = _boot(t.tree, d, base, '153', page='tabs.html?mb=0', extra='kurono.guiterms=1')
    try:
        if not _wait_ready(m, 1, 120):
            raise Bad('the page did not open')
        lg = m.text()
        main = re.search(r'\[LinuxSyscall\] Created process: firefox pid=(\d+)', lg)
        if not main:
            raise Bad('no firefox pid')
        main = main.group(1)
        time.sleep(2)
        lg = m.text()
        ips = re.findall(r'\[LinuxSyscall\] Created process: IPC Launch pid=(\d+)', lg)
        if not ips:
            raise Bad('no content process pid')
        cpid = ips[-1]
        mark = m.mark()
        killed = False
        for attempt in range(4):
            m.type('kcmd kos kill %s 9\n' % cpid)
            time.sleep(1.5)
            if ('[kos] signal 9 to pid ' + cpid) in m.text()[mark:] or ('Process exited: ' in m.text()[mark:] and cpid in m.text()[mark:]):
                killed = True; break
            m.key('alt', 'tab', hold=0.08)
            time.sleep(0.8)
        if not killed:
            raise Bad('could not kill the content process %s: %s' % (cpid, m.text()[mark:][-300:].replace('\n', ' ')))
        m.wait(r'never', 6)
        lg = m.text()
        after = lg[mark:]
        if re.search(r'Process exited:[^\n]*pid=%s\b' % main, lg) or '[ffexit]' in after or re.search(r'Process exited: [^\n]*pid=%s\b' % main, after):
            raise Bad('the browser process died on the content process crash')
        if not ('/kos] signal 9' in after or 'Process exited' in after):
            raise Bad('no content process death in the log')
        t.note = 'content process %s died, firefox %s stayed' % (cpid, main)
    finally:
        m.kill()

TESTS = {'ff_tabs_140': ff_tabs_140, 'ff_tabs_153': ff_tabs_153, 'ff_tabs_crash': ff_tabs_crash}
