import time
from klib import Bad
STATE = 'hvteardown'
BUDGET = 120


def hvteardown(t):
    """a refused guest cpu teardown keeps the memory; the next destroy works on the real pointers"""
    m = t.m
    mark = m.mark()
    m.type('k kcmd vm state\n')
    m.expect(r'@@alpine vm: running', 20, 'the guest is not running', after=mark)
    m.expect(r'@@end', 10, after=mark)
    mark = m.mark()
    m.type('k kcmd vm kill\n')
    m.expect(r'\[vmhost\] guest stopped: killed', 30, 'the guest was not stopped', after=mark)
    m.expect(r'\[hvguest\] a guest cpu does not go away: its memory is kept', 10, 'the forced teardown refusal did not happen', after=mark)
    time.sleep(1.5)
    mark = m.mark()
    m.type('k kcmd vm start alpine\n')
    m.expect(r'@@end', 30, 'the start command did not end', after=mark)
    time.sleep(3)
    txt = m.text()
    if 'Heap: Double free' in txt:
        raise Bad('the second destroy freed a vcpu that was already freed')
    mark = m.mark()
    m.type('k kcmd vm resolve\n' if False else 'k echo tdok\n')
    m.expect(r'@@tdok', 15, 'kurono did not survive the second teardown', after=mark)
    m.expect(r'@@end', 10, after=mark)


TESTS = {'hvteardown': hvteardown}
