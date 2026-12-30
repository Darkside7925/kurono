# host check of the bluetooth LE HOGP report-map reader at a chosen ATT MTU
import os, shutil, subprocess
from klib import Bad, NotRun
STATE = None
BUDGET = 30


def test(t):
    """the LE HOGP client reads the whole report map at MTU 23 and MTU 185"""
    d = t.dir
    src = t.tree + '/kld/lx_emul/kimpl/lx_bthogp.c'
    stub = t.tree + '/tools/bt/emu/hogpstub'
    shutil.copyfile(src, d + '/lx_bthogp.c')
    shutil.copyfile(stub + '/lx_kshim.h', d + '/lx_kshim.h')
    out = d + '/hogp_test'
    r = subprocess.run(['gcc', '-std=gnu11', '-O1', '-w', '-o', out,
                        t.tree + '/tools/bt/emu/hogp_test.c', d + '/lx_bthogp.c',
                        '-I' + stub],
                       cwd=t.tree, capture_output=True, text=True, timeout=30)
    if r.returncode:
        raise NotRun('hogp host test does not compile: ' + (r.stderr or r.stdout)[-300:])
    r = subprocess.run(['timeout', '20', out], cwd=t.tree, capture_output=True,
                       text=True, errors='replace', timeout=30)
    out_txt = r.stdout + r.stderr
    if r.returncode:
        raise Bad('hogp host test exit %d: %s' % (r.returncode, ' | '.join(out_txt.strip().split('\n')[-4:])[-300:]))
    if 'FAIL' in out_txt or 'hogp_test PASS' not in out_txt:
        raise Bad('hogp host test did not pass: ' + ' | '.join(out_txt.strip().split('\n')[-4:])[-300:])
