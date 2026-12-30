# POSIX locks and name limits on the ext4 data volume (tools/ktest/data/posixlock.c)
import os, subprocess, time
from klib import Bad
from states import PORT
STATE = 'ext4'
BUDGET = 150
HERE = os.path.dirname(os.path.realpath(__file__))


def client():
    out = HERE + '/../web/posixlock'
    src = HERE + '/../data/posixlock.c'
    if not os.path.exists(out) or os.path.getmtime(out) < os.path.getmtime(src):
        tmp = '%s.%d' % (out, os.getpid())
        subprocess.check_call(['musl-gcc', '-static', '-s', '-O2', '-o', tmp, src])
        os.replace(tmp, out)


def test(t):
    """O_EXCL, locks and long names on the ext4 data volume"""
    client()
    m = t.m
    m.open_terminal(t)
    time.sleep(1.0)
    m.type('k(){ "$@" 2>&1|sed s/^/@@/ >/dev/kmsg; echo @@end >/dev/kmsg; }\n')
    time.sleep(0.5)
    mark = m.mark()
    m.type('clear; curl -s -o /tmp/posixlock http://10.0.2.100:%d/posixlock; chmod +x /tmp/posixlock; /tmp/posixlock /home/user 0 >/tmp/pl.txt 2>&1; k sh -c \'grep FAIL /tmp/pl.txt | head -n 3; echo @@pass=$(grep -c PASS /tmp/pl.txt); tail -n 1 /tmp/pl.txt\'\n' % PORT)
    m.expect(r'@@posixlock done', 120, 'the posix program did not finish (ext4)', after=mark)
    out = m.text()[mark:]
    bad = [l.split('@@', 1)[-1] for l in out.split('\n') if l.startswith('@@FAIL')]
    if bad or '@@posixlock done fail=0' not in out:
        done = [l.split('@@', 1)[-1] for l in out.split('\n') if l.startswith('@@posixlock done')]
        raise Bad('; '.join(bad)[:600] or ('; '.join(done)[:200] or 'no pass line'))
    import re
    mm = re.search(r'@@pass=(\d+)', out)
    t.note = '%s checks' % (mm.group(1) if mm else '?')
