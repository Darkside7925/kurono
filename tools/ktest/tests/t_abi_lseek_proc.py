import os, re, subprocess
from klib import Bad
from states import PORT
_T = os.path.dirname(os.path.realpath(__file__)) + '/..'
_SRC = _T + '/../abi'
if os.path.exists('/usr/bin/musl-gcc'):
    subprocess.run(['musl-gcc', '-O1', '-static', '-o', _T + '/web/lseek_proc', _SRC + '/lseek_proc.c'], check=True)
STATE = 'term'
BUDGET = 60


def test(t):
    m = t.m
    mark = m.mark()
    m.type('curl -so /tmp/lseek_proc http://10.0.2.100:%d/lseek_proc; chmod +x /tmp/lseek_proc; k /tmp/lseek_proc\n' % PORT)
    r = m.wait(r'(sn|lsp|udg): (PASS|FAILED)[^\n]*', 45, mark)
    if not r or r.group(2) != 'PASS':
        lines = [l.split('@@', 1)[-1] for l in m.text()[mark:].split('\n') if any(x in l for x in ('sn:', 'lsp:', 'udg:'))]
        raise Bad('; '.join(lines)[:400] or 'no answer')
