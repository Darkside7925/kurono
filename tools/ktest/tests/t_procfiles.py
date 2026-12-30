import re
from klib import Bad

STATE = 'term'
BUDGET = 40


def procstat(t):
    """a missing /proc/<pid> is ENOENT like on linux; busybox killall writes through the stat line, so an empty read kills it"""
    m = t.m
    mark = m.mark()
    m.type("k sh -c 'cat /proc/999999/stat >/tmp/o 2>/tmp/e; echo rc=$?'\n")
    m.expect(r'@@end', 10, 'no answer', after=mark)
    out = m.text()[mark:]
    if 'rc=1' not in out:
        raise Bad('open of a missing /proc/<pid>/stat answered: %r' % out[-200:])
    if re.search(r'\[usrflt\]|\[ffault\]|RAWEXC', out):
        raise Bad('a fault: %r' % out[-200:])
    mark = m.mark()
    m.type("k sh -c 'for i in $(seq 1 20); do : & done; killall -9 nosuch 2>/dev/null; echo krc=$?'\n")
    m.expect(r'@@end', 20, 'the killall loop did not end', after=mark)
    out = m.text()[mark:]
    if 'krc=' not in out:
        raise Bad('killall did not answer: %r' % out[-200:])
    if re.search(r'\[usrflt\]|\[ffault\]|RAWEXC', out):
        raise Bad('killall faulted: %r' % out[-300:])


TESTS = {'procstat': procstat}
