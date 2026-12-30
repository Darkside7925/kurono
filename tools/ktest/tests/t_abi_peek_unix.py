import os, re, subprocess
from klib import Bad
from states import PORT
_T = os.path.dirname(os.path.realpath(__file__)) + '/..'
_SRC = _T + '/../abi'
if os.path.exists('/usr/bin/musl-gcc'):
    subprocess.run(['musl-gcc', '-O1', '-static', '-o', _T + '/web/peek_unix', _SRC + '/peek_unix.c'], check=True)
STATE = 'term'
BUDGET = 60


def test(t):
    m = t.m
    mark = m.mark()
    m.type('curl -so /tmp/peek_unix http://10.0.2.100:%d/peek_unix; chmod +x /tmp/peek_unix; k /tmp/peek_unix\n' % PORT)
    r = m.wait(r'pku: (PASS|FAIL(ED)?)[^\n]*', 45, mark)
    if not r or r.group(1) != 'PASS':
        lines = [l.split('@@', 1)[-1] for l in m.text()[mark:].split('\n') if 'pku:' in l]
        raise Bad('; '.join(lines)[:400] or 'no answer')
