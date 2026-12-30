import time
from klib import Bad
STATE = 'hvdeb'
BUDGET = 300


def cmd(m, text, timeout=30, want=None):
    mark = m.mark()
    m.type('k kcmd vm exec ' + text + '\n')
    m.expect(r'@@guest exit 0', timeout, 'guest command failed: ' + text, after=mark)
    m.expect(r'@@end', 10, 'command did not end: ' + text, after=mark)
    if want:
        m.expect(want, 1, 'wrong answer for ' + text, after=mark)
    time.sleep(0.2)


def hvdeb(t):
    """Debian reaches its agent, disk, network and opens a window beside the hypervisor"""
    m = t.m
    mark = m.mark()
    m.type('k kcmd vm state\n')
    m.expect(r'@@debian vm: running', 20, 'the guest is not running', after=mark)
    m.expect(r'agent: ready', 5, 'the guest agent is not ready', after=mark)
    m.expect(r'guest ram mb: [0-9]+, resident mb: [0-9]+', 5, 'guest memory line missing', after=mark)
    m.expect(r'@@end', 10, 'vm state did not end', after=mark)
    time.sleep(0.2)
    mark = m.mark()
    m.type('k kcmd vm xprep\n')
    m.expect(r'@@guest tools', 90, 'xprep failed', after=mark)
    m.expect(r'@@end', 10, 'xprep did not end', after=mark)
    time.sleep(0.2)
    cmd(m, 'cat /etc/os-release', 30, r'Debian')
    cmd(m, 'dd if=/dev/zero of=/root/hvtest.bin bs=1024 count=64', 60)
    cmd(m, 'md5sum /root/hvtest.bin', 30, r'fcd6bcb56c1689fcef28b57c22475bad')
    cmd(m, 'ping -c 1 -q -W 2 10.0.3.1', 30, r'1 received')
    mark = m.mark()
    m.type('k kcmd vm term new\n')
    m.expect(r'@@vm: opening a new Linux terminal', 20, 'the terminal was not asked', after=mark)
    m.expect(r'@@end', 10, 'term new did not end', after=mark)
    m.expect(r'\[wl\] window', 90, 'no window came from the guest')


TESTS = {'hvdeb': hvdeb}
