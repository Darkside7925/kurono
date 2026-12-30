# POSIX file locks and create-only syscalls in the guest (tools/ktest/data/posixlock.c)
import os, subprocess, time
from klib import Bad
from states import PORT
STATE = 'term'
BUDGET = 120
HERE = os.path.dirname(os.path.realpath(__file__))


def client():
    out = HERE + '/../web/posixlock'
    src = HERE + '/../data/posixlock.c'
    if not os.path.exists(out) or os.path.getmtime(out) < os.path.getmtime(src):
        tmp = '%s.%d' % (out, os.getpid())
        subprocess.check_call(['musl-gcc', '-static', '-s', '-O2', '-o', tmp, src])
        os.replace(tmp, out)


def run_dir(t, path, modes):
    client()
    m = t.m
    mark = m.mark()
    m.type('clear; curl -s -o /tmp/posixlock http://10.0.2.100:%d/posixlock; chmod +x /tmp/posixlock; /tmp/posixlock %s %d >/tmp/pl.txt 2>&1; k sh -c \'grep FAIL /tmp/pl.txt | head -n 3; echo @@pass=$(grep -c PASS /tmp/pl.txt); tail -n 1 /tmp/pl.txt\'\n' % (PORT, path, modes))
    m.expect(r'@@posixlock done', 90, 'the posix program did not finish (' + path + ')', after=mark)
    out = m.text()[mark:]
    bad = [l.split('@@', 1)[-1] for l in out.split('\n') if l.startswith('@@FAIL')]
    if bad or '@@posixlock done fail=0' not in out:
        done = [l.split('@@', 1)[-1] for l in out.split('\n') if l.startswith('@@posixlock done')]
        raise Bad('; '.join(bad)[:600] or ('; '.join(done)[:200] or 'no pass line'))
    import re
    mm = re.search(r'@@pass=(\d+)', out)
    return int(mm.group(1)) if mm else 0


def test(t):
    """O_EXCL, mkdir, link, rename NOREPLACE, flock and fcntl locks work and race to one winner"""
    n = run_dir(t, '/tmp', 0)
    t.note = 'ram: %d checks' % n
