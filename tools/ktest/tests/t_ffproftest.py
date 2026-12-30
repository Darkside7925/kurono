# boot self-test of the firefox profile carry on the real stores: power cuts at three stages,
# a full store, a 300 MB profile.
import os, re, shutil, subprocess, tarfile, threading, time
import klib
import states
from klib import Bad, NotRun
STATE = None
BUDGET = 600
PROF = '/home/user/.mozilla/firefox/kurono.default/'
ESR = os.environ.get('KTEST_FFESR', '$HOME/kw/ff/FIREFOX_ESR22.TAR')


def _overlay(path, backing):
    klib.sh('qemu-img create -q -f qcow2 -F qcow2 -b %s %s' % (backing, path))


def _boot(tree, disk, d, flags, rx, timeout=90, kill_on_rx=True):
    vf = d + '/vars'
    with klib.fatmount(disk) as mnt:
        klib.put_flags(mnt, tree, 'kurono.ken.enforce=0 kurono.boot.nodecide=1 ' + flags, d)
    shutil.copyfile(klib.GOLD + '/laptop.vars', vf)
    klib.path5(vf)
    m = klib.Machine(d + '/m%d' % int(time.time() * 1000), disk, vf, d + '/ram', share=True)
    klib.boot_menu(m)
    r = m.wait(rx, timeout)
    log = m.text()
    if r is None:
        m.kill()
        raise Bad('no "%s" in %s s: %s' % (rx, timeout, [l for l in log.split('\n') if 'ffproftest' in l or 'fftl' in l][-6:]))
    if kill_on_rx:
        m.kill()
    return log, m


def _base_kfs(t):
    d = t.dir
    sig = klib.build_signature(t.tree)
    klib.use(sig)
    base = d + '/base.qcow2'
    klib.overlay(base, klib.roomy_disk(t.tree, sig))
    return base


def _make(tree, base, d, spec, timeout=90):
    disk = d + '/base_work.qcow2'
    shutil.copyfile(base, disk)
    log, _ = _boot(tree, disk, d, 'kurono.ffproftest=' + spec, r'\[ffproftest\] make ok=1[^\n]*free_mb=\d+\n', timeout)
    m = re.search(r'\[ffproftest\] make ok=1 src=([0-9a-f]+) files=(\d+) mb=(\d+) free_mb=(\d+)', log)
    if not m:
        raise Bad('make failed: ' + '; '.join(l for l in log.split('\n') if 'ffproftest' in l))
    return disk, m.group(1)


def _run(tree, disk, d, flags, timeout=90):
    log, _ = _boot(tree, disk, d, 'kurono.ffproftest=run ' + flags, r'\[ffproftest\] run [^\n]*free_mb=\d+\n', timeout)
    m = re.search(r'\[ffproftest\] run ok=(\d) src=([0-9a-f]+) dst=([0-9a-f]+) files=(\d+) tfiles=(\d+) free_mb=(\d+)', log)
    if not m:
        raise Bad('no run line: ' + '; '.join(l for l in log.split('\n') if 'ffproftest' in l or 'fftl' in l)[-500:])
    return m



def _nbd_connect(img):
    last = ''
    for _ in range(40):
        for i in range(16):
            dev = '/dev/nbd%d' % i
            r = subprocess.run(['qemu-nbd', '-f', 'qcow2', '--cache=unsafe', '--discard=unmap', '-c', dev, img],
                               capture_output=True, text=True)
            if r.returncode == 0:
                return dev
            last = r.stderr[-120:]
        time.sleep(0.1)
    raise NotRun('no free nbd: ' + last)


def _nbd_parts(dev):
    for _ in range(300):
        if os.path.exists(dev + 'p5'):
            return
        subprocess.run(['partx', '-u', dev], capture_output=True)
        subprocess.run(['blockdev', '--rereadpt', dev], capture_output=True)
        time.sleep(0.05)
    raise Bad('no partition nodes on ' + dev)


def _base_ext4(t):
    d = t.dir
    sig = klib.build_signature(t.tree)
    klib.use(sig)
    out = '%s/%s/ffext4_1500.qcow2' % (klib.CACHE, sig)
    with klib.lock('ffext4-' + sig):
        if os.path.exists(out):
            return out
        if not os.path.exists(ESR):
            raise NotRun('no 140 package at ' + ESR)
        tmp = out + '.new'
        if os.path.exists(tmp):
            os.unlink(tmp)
        _overlay(tmp, klib.roomy_disk(t.tree, sig))
        dev = _nbd_connect(tmp)
        try:
            _nbd_parts(dev)
            # a 1500 MB KURONO-DATA partition in the gap after KURONO (p5)
            knee = 3444117503
            start = (knee + 1 + 2047) // 2048 * 2048
            sectors = 1500 * 2048
            r = subprocess.run(['sgdisk', '-a', '1', '-n', '10:%d:+%d' % (start, sectors), '-t', '10:8300',
                                '-c', '10:KURONO-DATA', dev], capture_output=True, text=True)
            if r.returncode:
                raise Bad('sgdisk: ' + r.stderr[-200:])
            _nbd_parts(dev)
            guid = ''
            for _ in range(100):
                q = subprocess.run(['sgdisk', '-i', '10', dev], capture_output=True, text=True)
                m = re.search(r'Partition unique GUID:\s*([0-9A-Fa-f-]+)', q.stdout)
                if m:
                    guid = m.group(1).lower()
                    break
                time.sleep(0.05)
            if not guid:
                raise Bad('no guid for p10')
            work = d + '/ext4seed'
            shutil.rmtree(work, ignore_errors=True)
            os.makedirs(work)
            for sub in ('home/user/Documents', 'home/user/Downloads', 'home/user/Desktop', 'home/user/Pictures',
                        'home/user/Music', 'home/user/Videos', 'root', 'apps', 'opt', 'etc', 'var', 'srv',
                        'home/user/.config/kurono'):
                os.makedirs(work + '/' + sub, exist_ok=True)
            with tarfile.open(ESR) as tf:
                for mem in tf:
                    name = mem.name
                    if not name.startswith('firefox/') or mem.isdir():
                        continue
                    dst = work + '/apps/' + name
                    os.makedirs(os.path.dirname(dst), exist_ok=True)
                    f = tf.extractfile(mem)
                    if f is not None:
                        with open(dst, 'wb') as o:
                            shutil.copyfileobj(f, o)
                        os.chmod(dst, mem.mode & 0o7777)
            img = d + '/data.ext4'
            with open(img, 'wb') as f:
                f.truncate(1500 << 20)
            feats = 'none,has_journal,ext_attr,resize_inode,dir_index,filetype,extent,64bit,flex_bg,metadata_csum_seed,sparse_super,large_file,huge_file,dir_nlink,extra_isize,metadata_csum'
            r = subprocess.run(['mkfs.ext4', '-q', '-F', '-b', '4096', '-i', '16384', '-I', '256', '-L', 'KURONO-DATA',
                                '-J', 'size=64', '-E', 'lazy_itable_init=0,lazy_journal_init=0', '-O', feats,
                                '-d', work, img], capture_output=True, text=True)
            if r.returncode:
                raise Bad('mkfs.ext4: ' + r.stderr[-300:])
            dd = subprocess.run(['dd', 'if=' + img, 'of=' + dev + 'p10', 'bs=1M', 'conv=notrunc', 'status=none'],
                                capture_output=True, text=True)
            if dd.returncode:
                raise Bad('dd to p10: ' + dd.stderr[-200:])
            os.unlink(img)
            shutil.rmtree(work, ignore_errors=True)
        finally:
            subprocess.run(['qemu-nbd', '-d', dev], capture_output=True)
            for _ in range(500):
                if not os.path.exists('/sys/block/%s/pid' % os.path.basename(dev)):
                    break
                time.sleep(0.01)
        with klib.fatmount(tmp) as mnt:
            open(mnt + '/DATAFS.CFG', 'w').write('fs=ext4\npart=%s\nstate=ready\njournal=1\n' % guid)
        os.rename(tmp, out)
    return out


def _base_ext4_work(t, base, d):
    disk = d + '/ext4_work.qcow2'
    shutil.copyfile(base, disk)
    return disk

def prof_big_kfs(t):
    """a 300 MB profile is carried over and the original stays byte-identical, on KFS"""
    d = t.dir
    base = _base_kfs(t)
    disk, src = _make(t.tree, base, d, 'make:300')
    m = _run(t.tree, disk, d, '')
    t.note = 'src=%s dst=%s files=%s tfiles=%s free_mb=%s' % (src, m.group(3), m.group(4), m.group(5), m.group(6))
    if m.group(1) != '1' or m.group(2) != src or m.group(3) != src:
        raise Bad(t.note)
    if m.group(4) != m.group(5) or int(m.group(4)) < 2:
        raise Bad(t.note)


def prof_full_kfs(t):
    """a full KFS store refuses the profile copy and leaves the 140 profile alone"""
    d = t.dir
    base = _base_kfs(t)
    disk, src = _make(t.tree, base, d, 'makefull:300:100')
    m = _run(t.tree, disk, d, '')
    t.note = 'src=%s dst=%s free_mb=%s' % (src, m.group(3), m.group(6))
    if m.group(1) != '0' or m.group(2) != src:
        raise Bad(t.note)


def prof_cut_kfs(t):
    """power cuts at mid-copy, after copy, after sync and after rename leave the 140 profile byte-identical on KFS"""
    d = t.dir
    base = _base_kfs(t)
    disk, src0 = _make(t.tree, base, d, 'make:4')
    out = []
    for stage in ('mid', 'copy', 'sync', 'rename'):
        c = d + '/cut_' + stage + '.qcow2'
        _overlay(c, disk)
        cd = d + '/c_' + stage
        os.makedirs(cd, exist_ok=True)
        _boot(t.tree, c, cd, 'kurono.ffproftest=run kurono.ffprof.pause=' + stage, r'\[fftl\] profile test pause ' + stage, 90)
        m = _run(t.tree, c, cd, '')
        if m.group(1) != '1' or m.group(2) != src0 or m.group(3) != src0:
            raise Bad('%s: src0=%s run=%s' % (stage, src0, m.group(0)))
        out.append('%s ok' % stage)
    t.note = ', '.join(out)



def _page_boot(tree, disk, d, extra, want, timeout=120):
    vf = d + '/vars_page'
    with klib.fatmount(disk) as mnt:
        klib.put_flags(mnt, tree, 'kurono.ken.enforce=0 kurono.boot.nodecide=1 kurono.fftrace=1 '
                       'kurono.gui.run=firefox+http://10.0.2.100:%d/prof.html?get%s' % (klib.WEB, extra), d)
    shutil.copyfile(klib.GOLD + '/laptop.vars', vf)
    klib.path5(vf)
    m = klib.Machine(d + '/mp%d' % int(time.time() * 1000), disk, vf, d + '/ramp', share=True)
    klib.boot_menu(m)
    r = m.wait(r'\[wl\] title [^\n]*kprof get ver=(\d+)', timeout)
    if not r:
        log = m.text()
        m.kill()
        raise Bad('no page: ' + '; '.join(l for l in log.split('\n') if 'fftl' in l)[-400:])
    if r[1] != want:
        log = m.text()
        m.kill()
        raise Bad('firefox %s opened, not %s' % (r[1], want))
    return m


def _finish_page(m, extra_wait=0):
    time.sleep(extra_wait + 2)
    log = m.text()
    m.cmd('quit')
    m.p.wait(20)
    return log


def prof_room_kfs(t):
    """full KFS: 153 is refused before unpacking, the refusal is remembered, the next start tells nothing new"""
    d = t.dir
    base = _base_kfs(t)
    disk, src = _make(t.tree, base, d, 'makefull:300:100')
    if not os.path.exists(states.NEXT):
        raise NotRun('no FFNEXT.TAR')
    with klib.fatmount(disk) as mnt:
        shutil.copyfile(states.NEXT, mnt + '/FFNEXT.TAR')
    m = _page_boot(t.tree, disk, d, '', '140', 150)
    # wait until the refusal marker was saved with the next autosave
    ref = m.text().find('no room for the 153 profile copy')
    got_save = False
    for _ in range(120):
        t2 = m.text()
        if ref >= 0 and '[persist] saved' in t2[ref:]:
            got_save = True
            break
        time.sleep(0.2)
    l2 = _finish_page(m)
    if ref < 0:
        raise Bad('no refusal line: ' + '; '.join(l for l in l2.split('\n') if 'fftl' in l)[-400:])
    if not got_save:
        raise Bad('the refusal was not saved')
    if 'FFNEXT.TAR found' in l2 or 'reinstalling over the saved install' in l2 or 'FFNEXT.TAR read start' in l2:
        raise Bad('153 was unpacked despite the refusal')
    m = _page_boot(t.tree, disk, d, '', '140', 150)
    l3 = _finish_page(m)
    t.note = 'boot 2 refused 153, boot 3 started 140 without a new refusal'
    if 'no room for the 153 profile copy' in l3:
        raise Bad('the refusal was not remembered')
    if 'FFNEXT.TAR found' in l3 or 'reinstalling over the saved install' in l3:
        raise Bad('153 was unpacked again after the remembered refusal')


def prof_big_ext4(t):
    """a 300 MB profile is carried over and the original stays byte-identical, on ext4"""
    d = t.dir
    base = _base_ext4(t)
    disk = _base_ext4_work(t, base, d)
    disk, src = _make(t.tree, disk, d, 'make:300')
    m = _run(t.tree, disk, d, '')
    t.note = 'src=%s dst=%s files=%s tfiles=%s free_mb=%s' % (src, m.group(3), m.group(4), m.group(5), m.group(6))
    if m.group(1) != '1' or m.group(2) != src or m.group(3) != src or m.group(4) != m.group(5):
        raise Bad(t.note)


def prof_full_ext4(t):
    """a full ext4 volume refuses the profile copy and leaves the 140 profile alone"""
    d = t.dir
    base = _base_ext4(t)
    disk = _base_ext4_work(t, base, d)
    disk, src = _make(t.tree, disk, d, 'makefull:300:100')
    m = _run(t.tree, disk, d, '')
    t.note = 'src=%s dst=%s free_mb=%s' % (src, m.group(3), m.group(6))
    if m.group(1) != '0' or m.group(2) != src:
        raise Bad(t.note)


def prof_cut_ext4(t):
    """power cuts at mid-copy, after copy, after sync and after rename leave the 140 profile byte-identical on ext4"""
    d = t.dir
    base = _base_ext4(t)
    disk = _base_ext4_work(t, base, d)
    disk, src0 = _make(t.tree, disk, d, 'make:4')
    out = []
    for stage in ('mid', 'copy', 'sync', 'rename'):
        c = d + '/cut_' + stage + '.qcow2'
        _overlay(c, disk)
        cd = d + '/c_' + stage
        os.makedirs(cd, exist_ok=True)
        _boot(t.tree, c, cd, 'kurono.ffproftest=run kurono.ffprof.pause=' + stage, r'\[fftl\] profile test pause ' + stage, 90)
        m = _run(t.tree, c, cd, '')
        if m.group(1) != '1' or m.group(2) != src0 or m.group(3) != src0:
            raise Bad('%s: src0=%s run=%s' % (stage, src0, m.group(0)))
        out.append('%s ok' % stage)
    t.note = ', '.join(out)


def prof_room_ext4(t):
    """full ext4 data volume: 153 is refused before unpacking, the refusal is remembered"""
    d = t.dir
    base = _base_ext4(t)
    disk = _base_ext4_work(t, base, d)
    disk, src = _make(t.tree, disk, d, 'makefull:300:100')
    if not os.path.exists(states.NEXT):
        raise NotRun('no FFNEXT.TAR')
    with klib.fatmount(disk) as mnt:
        shutil.copyfile(states.NEXT, mnt + '/FFNEXT.TAR')
    m = _page_boot(t.tree, disk, d, '', '140', 150)
    ref = m.text().find('no room for the 153 profile copy')
    l2 = _finish_page(m, 3)
    if ref < 0:
        raise Bad('no refusal line: ' + '; '.join(l for l in l2.split('\n') if 'fftl' in l)[-400:])
    if 'FFNEXT.TAR found' in l2 or 'reinstalling over the saved install' in l2 or 'FFNEXT.TAR read start' in l2:
        raise Bad('153 was unpacked despite the refusal')
    m = _page_boot(t.tree, disk, d, '', '140', 150)
    l3 = _finish_page(m)
    t.note = 'boot 2 refused 153, boot 3 started 140 without a new refusal'
    if 'no room for the 153 profile copy' in l3:
        raise Bad('the refusal was not remembered')
    if 'FFNEXT.TAR found' in l3 or 'reinstalling over the saved install' in l3:
        raise Bad('153 was unpacked again after the remembered refusal')

TESTS = {'prof_room_ext4': prof_room_ext4, 'prof_big_kfs': prof_big_kfs, 'prof_full_kfs': prof_full_kfs, 'prof_cut_kfs': prof_cut_kfs, 'prof_room_kfs': prof_room_kfs, 'prof_big_ext4': prof_big_ext4, 'prof_full_ext4': prof_full_ext4, 'prof_cut_ext4': prof_cut_ext4}
