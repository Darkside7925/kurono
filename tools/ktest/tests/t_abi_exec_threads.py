import os, re, subprocess
from klib import Bad
from states import PORT
_T = os.path.dirname(os.path.realpath(__file__)) + '/..'
_SRC = _T + '/../abi'
if os.path.exists('/usr/bin/musl-gcc'):
    subprocess.run(['musl-gcc', '-O1', '-static', '-pthread', '-o', _T + '/web/exec_threads', _SRC + '/exec_threads.c'], check=True)
STATE = 'term'
BUDGET = 60


def test(t):
    """execve ends the other threads; a secondary thread's exec is the process"""
    m = t.m
    mark = m.mark()
    m.type('curl -so /tmp/exec_threads http://10.0.2.100:%d/exec_threads; chmod +x /tmp/exec_threads; k /tmp/exec_threads\n' % PORT)
    r = m.wait(r'exect: (PASS|FAILED)[^\n]*', 45, mark)
    if not r or r.group(1) != 'PASS':
        lines = [l.split('@@', 1)[-1] for l in m.text()[mark:].split('\n') if 'exect:' in l]
        raise Bad('; '.join(lines)[:400] or 'no answer')
