import os, re, subprocess
from klib import Bad
from states import PORT
_T = os.path.dirname(os.path.realpath(__file__)) + '/..'
_SRC = _T + '/../abi'
if os.path.exists('/usr/bin/musl-gcc'):
    subprocess.run(['musl-gcc', '-O1', '-static', '-o', _T + '/web/wait4_signal', _SRC + '/wait4_signal.c'], check=True)
STATE = 'term'
BUDGET = 60


def test(t):
    """a program parked in wait4 wakes on TERM, INT and TSTP and takes the signal"""
    m = t.m
    mark = m.mark()
    m.type('curl -so /tmp/wait4_signal http://10.0.2.100:%d/wait4_signal; chmod +x /tmp/wait4_signal; k /tmp/wait4_signal\n' % PORT)
    r = m.wait(r'wsig: (PASS|FAILED)[^\n]*', 45, mark)
    if not r or r.group(1) != 'PASS':
        lines = [l.split('@@', 1)[-1] for l in m.text()[mark:].split('\n') if 'wsig:' in l]
        raise Bad('; '.join(lines)[:400] or 'no answer')
