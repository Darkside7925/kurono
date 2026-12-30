# host check of the power poller's firmware name lookups and output
import os, shutil, subprocess
from klib import Bad, NotRun
STATE = None
BUDGET = 30


def test(t):
    """the power poller looks the battery and AC names up once"""
    d = t.dir
    stub = t.tree + '/tools/kpower/kpowerstub'
    out = d + '/kpower_test'
    os.makedirs(d, exist_ok=True)
    r = subprocess.run(['gcc', '-std=gnu11', '-O1', '-w', '-o', out,
                        t.tree + '/tools/kpower/kpower_test.c',
                        t.tree + '/kld/power/kpower.c',
                        '-I' + stub, '-I' + t.tree + '/kld'],
                       cwd=t.tree, capture_output=True, text=True, timeout=30)
    if r.returncode:
        raise NotRun('kpower host test does not compile: ' + (r.stderr or r.stdout)[-300:])
    r = subprocess.run(['timeout', '20', out], cwd=t.tree, capture_output=True,
                       text=True, errors='replace', timeout=30)
    out_txt = r.stdout + r.stderr
    if r.returncode:
        raise Bad('kpower host test exit %d: %s' % (r.returncode, ' | '.join(out_txt.strip().split('\n')[-4:])[-300:]))
    if 'FAIL' in out_txt or 'kpower_test PASS' not in out_txt:
        raise Bad('kpower host test did not pass: ' + ' | '.join(out_txt.strip().split('\n')[-4:])[-300:])
