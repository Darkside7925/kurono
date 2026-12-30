import os, re, subprocess
from klib import Bad
from states import PORT
_T = os.path.dirname(os.path.realpath(__file__)) + '/..'
_SRC = _T + '/../abi'
if os.path.exists('/usr/bin/musl-gcc'):
    subprocess.run(['musl-gcc', '-O1', '-static', '-o', _T + '/web/dgram_room', _SRC + '/dgram_room.c'], check=True)
STATE = 'term'
BUDGET = 60


def test(t):
    m = t.m
    mark = m.mark()
    m.type('curl -so /tmp/dgram_room http://10.0.2.100:%d/dgram_room; chmod +x /tmp/dgram_room; k /tmp/dgram_room\n' % PORT)
    r = m.wait(r'dgr: (PASS|FAIL(ED)?)[^\n]*', 45, mark)
    if not r or r.group(1) != 'PASS':
        lines = [l.split('@@', 1)[-1] for l in m.text()[mark:].split('\n') if 'dgr:' in l]
        raise Bad('; '.join(lines)[:400] or 'no answer')
