import os, re, subprocess
from klib import Bad
from states import PORT
_T = os.path.dirname(os.path.realpath(__file__)) + '/..'
if os.path.exists('/usr/bin/musl-gcc'):
    subprocess.run(['musl-gcc', '-O1', '-static', '-o', _T + '/web/epclose', _T + '/../abi/epoll_close.c'], check=True)
STATE = 'term'
BUDGET = 60


def test(t):
    """epoll follows the open file: close, dup, fork, SCM_RIGHTS, reuse, ET, oneshot, nested"""
    m = t.m
    mark = m.mark()
    m.type('curl -so /tmp/epclose http://10.0.2.100:%d/epclose; chmod +x /tmp/epclose; k /tmp/epclose\n' % PORT)
    r = m.wait(r'epclose: (PASS|FAILED)[^\n]*', 45, mark)
    if not r or r.group(1) != 'PASS':
        lines = [l.split('@@', 1)[-1] for l in m.text()[mark:].split('\n') if 'epclose:' in l and 'FAIL' in l]
        raise Bad('; '.join(lines)[:400] or 'no answer')
