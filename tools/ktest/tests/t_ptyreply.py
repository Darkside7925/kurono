# a terminal reply left in a pty input is dropped from the canonical records too.
import os, subprocess
from klib import Bad
from states import PORT
STATE = 'term'
BUDGET = 60
HERE = os.path.dirname(os.path.realpath(__file__))


def client():
    out = HERE + '/../web/ptyreply'
    src = HERE + '/../data/ptyreply.c'
    if not os.path.exists(out) or os.path.getmtime(out) < os.path.getmtime(src):
        tmp = '%s.%d' % (out, os.getpid())
        subprocess.check_call(['musl-gcc', '-static', '-s', '-O2', '-o', tmp, src])
        os.replace(tmp, out)


def test(t):
    """a reply committed to a canonical record is dropped and the next read gets only the keys"""
    client()
    m = t.m
    mark = m.mark()
    m.type('clear; curl -s -o /tmp/ptyreply http://10.0.2.100:%d/ptyreply; chmod +x /tmp/ptyreply; /tmp/ptyreply >/tmp/pr.txt 2>&1; k sh -c \'cat /tmp/pr.txt\'\n' % PORT)
    m.expect(r'@@PTYREPLY (PASS|FAIL)', 30, 'the ptyreply program did not finish', after=mark)
    out = m.text()[mark:]
    bad = [l.split('@@', 1)[-1] for l in out.split('\n') if l.startswith('@@FAIL')]
    if bad or '@@PTYREPLY PASS' not in out:
        raise Bad('; '.join(bad)[:400] or 'no PASS line')
    t.note = 'canonical record shrank with the dropped reply'
