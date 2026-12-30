# host-run tests of the lx_emul shim fixes
import os, subprocess
from klib import Bad, NotRun
STATE = None
BUDGET = 120


def _run_one(t, driver, binary, want):
    d = t.tree + '/kld'
    target = 'build/%s/%s' % (driver, binary)
    cmd = 'timeout 180 make -C kld driver=%s LINUX=../third_party/linux-6.12.99 %s' % (driver, target)
    r = subprocess.run(cmd, shell=True, cwd=t.tree, capture_output=True, text=True, timeout=200)
    if r.returncode:
        raise NotRun('build ' + driver + ' failed: ' + (r.stderr or r.stdout)[-300:])
    exe = d + '/' + target
    if not os.path.exists(exe):
        raise NotRun('missing ' + exe)
    r = subprocess.run('timeout 20 ' + exe, shell=True, cwd=t.tree, capture_output=True,
                       text=True, errors='replace', timeout=30)
    out = r.stdout + r.stderr
    if r.returncode:
        raise Bad(driver + ' exit %d: %s' % (r.returncode, ' | '.join(out.strip().split('\n')[-5:])[-300:]))
    if 'FAIL' in out or want not in out:
        raise Bad(driver + ' did not pass: ' + ' | '.join(out.strip().split('\n')[-5:])[-300:])


def test(t):
    """the lx_emul shim host tests pass (host programs on the real shim code)"""
    _run_one(t, 'shimtest', 'kld-shimtest.elf', '11/11 PASS')
    _run_one(t, 'kdrmtest', 'kld-kdrmtest.elf', '2/2 PASS')
