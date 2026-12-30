import time
from klib import Bad
STATE = 'hvballoon'
BUDGET = 180


def hvballoon(t):
    """the balloon gets pages back from a guest that runs beside the hypervisor"""
    m = t.m
    mark = m.mark()
    m.type('k kcmd vm state\n')
    m.expect(r'@@alpine vm: running', 20, 'the guest is not running', after=mark)
    m.expect(r'agent: ready', 5, 'the guest agent is not ready', after=mark)
    m.expect(r'@@end', 10, 'vm state did not end', after=mark)
    m.expect(r'\[vmmem\][^\n]*balloon [1-9][0-9]*/128 MB, took [1-9][0-9]* MB', 90, 'the balloon did not take pages')
    time.sleep(0.2)
    mark = m.mark()
    m.type('k kcmd vm exec uname -a\n')
    m.expect(r'@@Linux', 30, 'the guest stopped answering after the balloon', after=mark)
    m.expect(r'@@guest exit 0', 10, 'uname failed', after=mark)
    m.expect(r'@@end', 10, 'uname did not end', after=mark)


TESTS = {'hvballoon': hvballoon}
