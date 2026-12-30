import time
from klib import Bad
STATE = 'hvballoon4k'
BUDGET = 180


def hvballoon4k(t):
    """the balloon beside the hypervisor with 4 kb guest pages (kurono.vm.largept=0)"""
    m = t.m
    mark = m.mark()
    m.type('k kcmd vm state\n')
    m.expect(r'@@alpine vm: running', 20, 'the guest is not running', after=mark)
    m.expect(r'agent: ready', 5, 'the guest agent is not ready', after=mark)
    m.expect(r'@@end', 10, 'vm state did not end', after=mark)
    m.expect(r'\[vmmem\][^\n]*balloon [1-9][0-9]*/128 MB, took [1-9][0-9]* MB', 90, 'the balloon did not take pages')
    time.sleep(0.2)
    if 'unmap refused' in m.text():
        raise Bad('the hypervisor refused an unmap and the test freed the page')
    mark = m.mark()
    m.type('k kcmd vm exec uname -a\n')
    m.expect(r'@@Linux', 30, 'the guest stopped answering after the balloon', after=mark)
    m.expect(r'@@guest exit 0', 10, 'uname failed', after=mark)
    m.expect(r'@@end', 10, 'uname did not end', after=mark)


TESTS = {'hvballoon4k': hvballoon4k}
