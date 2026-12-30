import time
from klib import Bad
STATE = 'hvalp2'
BUDGET = 300


def cmd(t, m, text, timeout=30, want=None):
    mark = m.mark()
    m.type('k kcmd vm exec ' + text + '\n')
    m.expect(r'@@guest exit 0', timeout, 'guest command failed: ' + text, after=mark)
    m.expect(r'@@end', 10, 'command did not end: ' + text, after=mark)
    if want:
        m.expect(want, 1, 'wrong answer for ' + text, after=mark)
    time.sleep(0.2)


def hvfull(t):
    """two vcpus, disk, network and timers in Alpine beside the hypervisor, then stop and start"""
    m = t.m
    mark = m.mark()
    m.type('k kcmd vm state\n')
    m.expect(r'@@alpine vm: running', 20, 'the guest is not running', after=mark)
    m.expect(r'guest ram mb: 1024, resident mb: [0-9]+', 5, 'guest memory is not lazy', after=mark)
    m.expect(r'@@end', 10, 'vm state did not end', after=mark)
    time.sleep(0.2)
    mark = m.mark()
    m.type('k kcmd vm xprep\n')
    m.expect(r'@@guest tools', 60, 'xprep failed', after=mark)
    m.expect(r'@@end', 10, 'xprep did not end', after=mark)
    time.sleep(0.3)
    mark = m.mark()
    m.type('k kcmd vm exec nproc\n')
    m.expect(r'@@2', 20, 'the guest does not have two vcpus', after=mark)
    m.expect(r'@@guest exit 0', 10, 'nproc failed', after=mark)
    m.expect(r'@@end', 10, 'nproc did not end', after=mark)
    time.sleep(0.2)
    cmd(t, m, 'dd if=/dev/zero of=/root/hvtest.bin bs=1024 count=64', 60)
    cmd(t, m, 'busybox md5sum /root/hvtest.bin', 30, r'fcd6bcb56c1689fcef28b57c22475bad')
    cmd(t, m, 'ping -c 1 -q -W 2 10.0.3.1', 30, r'1 packets received')
    mark = m.mark()
    t0 = time.time()
    m.type('k kcmd vm exec sleep 2\n')
    m.expect(r'@@guest exit 0', 30, 'sleep did not return', after=mark)
    m.expect(r'@@end', 10, 'sleep did not end', after=mark)
    if time.time() - t0 < 1.5:
        raise Bad('sleep 2 returned too quickly')
    time.sleep(0.2)
    m.type('k kcmd vm stop\n')
    m.expect(r'@@vm: asked the guest to shut down', 10, 'stop was not asked', after=mark)
    m.expect(r'\[vmhost\] clean shutdown', 90, 'the guest did not stop cleanly')
    mark = m.mark()
    m.type('k kcmd vm start alpine\n')
    m.expect(r'@@vm: starting alpine', 30, 'the guest did not start again', after=mark)
    m.expect(r'@@end', 10, 'start did not end', after=mark)
    m.type('k kcmd vm wait 180\n')
    m.expect(r'@@vm: guest agent ready', 180, 'the second start has no agent')
    m.expect(r'@@end', 10, 'wait did not end')
    time.sleep(0.3)
    cmd(t, m, 'uname -a', 30, r'Linux')
    if 'alpine' not in m.text()[-4000:].lower():
        raise Bad('the second start is not alpine')


TESTS = {'hvfull': hvfull}
