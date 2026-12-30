import os
from klib import Bad
from states import PORT
STATE, BUDGET = 'term', 400
HUNT_ONLY = True      # minutes on a small machine: run by name


def torture(t, load):
    m = t.m
    if load:
        m.type('curl -so /tmp/rs http://10.0.2.100:%d/rtstress; chmod +x /tmp/rs && (while :; do /tmp/rs beat 5; /tmp/rs fork 3; done) >/dev/null 2>&1 &\n' % PORT)
        m.wait(r'never', 3)
    for i in range(int(os.environ.get('KTEST_ROUNDS', '3'))):
        mark = m.mark()
        m.type('pthtest\n')
        r = m.wait(r'FUTEXTORTURE: (PASS all phases|FAIL[^\n]*)', 120, mark)
        if not r or 'PASS' not in r.group(0):
            raise Bad('round %d: %s' % (i, r.group(0) if r else 'no end: ' + ' '.join(x for x in m.text()[mark:].split('\n') if 'TORTURE' in x)[-300:]))
    t.note = '%d rounds' % (i + 1)


def test_alone(t):
    """futex torture and thread tests, nothing else running"""
    torture(t, False)


def test_load(t):
    """the same beside sound threads, busy threads and a fork storm"""
    torture(t, True)


TESTS = {'futex_alone': test_alone, 'futex_load': test_load}
