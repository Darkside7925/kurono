import os, re, subprocess
from klib import Bad
from states import PORT
_T = os.path.dirname(os.path.realpath(__file__)) + '/..'
_SRC = _T + '/../abi'
if os.path.exists('/usr/bin/musl-gcc'):
    subprocess.run(['musl-gcc', '-O1', '-static', '-o', _T + '/web/o4_zombie', _SRC + '/o4_zombie.c'], check=True)
STATE = 'noask'
BUDGET = 60


def test(t):
    """a kernel-launched program ending does not take another process's killed child record"""
    m = t.m
    mark = m.mark()
    m.type('curl -so /tmp/o4_zombie http://10.0.2.100:%d/o4_zombie; chmod +x /tmp/o4_zombie; cp /tmp/o4_zombie /kurono/linux/compat/bin/wl_shm_test; chmod +x /kurono/linux/compat/bin/wl_shm_test; wltest\n' % PORT)
    r = m.wait(r'o4z: (PASS|FAILED)[^\n]*', 45, mark)
    if not r or r.group(1) != 'PASS':
        lines = [l.split('@@', 1)[-1] for l in m.text()[mark:].split('\n') if 'o4z:' in l]
        raise Bad('; '.join(lines)[:400] or 'no answer')
