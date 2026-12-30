import time
from klib import Bad
STATE = 'hvboth'
BUDGET = 300


def cmd(m, text, timeout=30, want=None):
    mark = m.mark()
    m.type('k kcmd vm exec ' + text + '\n')
    m.expect(r'@@guest exit 0', timeout, 'guest command failed: ' + text, after=mark)
    m.expect(r'@@end', 10, 'command did not end: ' + text, after=mark)
    if want:
        m.expect(want, 1, 'wrong answer for ' + text, after=mark)
    time.sleep(0.2)


def hvboth(t):
    """Alpine and then Debian, one after the other, beside the hypervisor"""
    m = t.m
    cmd(m, 'cat /etc/os-release', 30, r'Alpine')
    mark = m.mark()
    m.type('k kcmd vm stop\n')
    m.expect(r'@@vm: asked the guest to shut down', 10, 'stop was not asked', after=mark)
    m.expect(r'\[vmhost\] clean shutdown', 90, 'alpine did not stop cleanly')
    mark = m.mark()
    m.type('k kcmd vm start debian\n')
    m.expect(r'@@vm: starting debian', 30, 'debian did not start', after=mark)
    m.expect(r'@@end', 10, 'start did not end', after=mark)
    m.type('k kcmd vm wait 180\n')
    m.expect(r'@@vm: guest agent ready', 180, 'debian has no agent')
    m.expect(r'@@end', 10, 'wait did not end')
    time.sleep(0.3)
    cmd(m, 'cat /etc/os-release', 30, r'Debian')
    mark = m.mark()
    m.type('k kcmd vm start alpine\n')
    m.expect(r'@@vm: not started: .*already running', 20, 'a second guest was accepted', after=mark)
    m.expect(r'@@end', 10, 'second start did not end', after=mark)


TESTS = {'hvboth': hvboth}
