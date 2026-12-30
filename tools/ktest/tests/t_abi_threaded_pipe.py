import os, re, subprocess
from klib import Bad
from states import PORT
_T = os.path.dirname(os.path.realpath(__file__)) + '/..'
_SRC = _T + '/../abi'
if os.path.exists('/usr/bin/musl-gcc'):
    subprocess.run(['musl-gcc', '-O1', '-static', '-pthread', '-o', _T + '/web/threaded_pipe', _SRC + '/threaded_pipe.c'], check=True)
STATE = 'term'
BUDGET = 60


def test(t):
    """a threaded program's pipes close when it exits, before the parent waits"""
    m = t.m
    mark = m.mark()
    m.type('curl -so /tmp/threaded_pipe http://10.0.2.100:%d/threaded_pipe; chmod +x /tmp/threaded_pipe; k /tmp/threaded_pipe\n' % PORT)
    r = m.wait(r'tpipe: (PASS|FAIL)[^\n]*', 45, mark)
    if not r or r.group(1) != 'PASS':
        lines = [l.split('@@', 1)[-1] for l in m.text()[mark:].split('\n') if 'tpipe:' in l]
        raise Bad('; '.join(lines)[:400] or 'no answer')
