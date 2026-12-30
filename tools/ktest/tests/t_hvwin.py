import os
import subprocess
import threading
import time
from klib import Bad
from states import PORT
STATE = 'hvterm'
BUDGET = 240
HERE = os.path.dirname(os.path.realpath(__file__))


def client():
    """the wayland window client, built beside the test pages the guest can fetch from"""
    out = HERE + '/../web/hvwin'
    src = HERE + '/../data/hvwin.c'
    if not os.path.exists(out) or os.path.getmtime(out) < os.path.getmtime(src):
        tmp = '%s.%d' % (out, threading.get_ident())
        subprocess.check_call(['musl-gcc', '-static', '-s', '-Os', '-o', tmp, src])
        os.replace(tmp, out)


def cmd(m, text, timeout=30, want=None):
    mark = m.mark()
    m.type('k kcmd vm exec ' + text + '\n')
    m.expect(r'@@guest exit 0', timeout, 'guest command failed: ' + text, after=mark)
    m.expect(r'@@end', 10, 'command did not end: ' + text, after=mark)
    if want:
        m.expect(want, 1, 'wrong answer for ' + text, after=mark)
    time.sleep(0.2)


def hvwin(t):
    """Alpine opens a wayland window beside the hypervisor"""
    client()
    m = t.m
    mark = m.mark()
    m.type('k kguest start alpine\n')
    m.expect(r'@@guest tools', 180, 'the guest tools were not laid', after=mark)
    m.expect(r'@@end', 10, 'kguest start did not end', after=mark)
    time.sleep(0.3)
    cmd(m, 'wget -q -O /tmp/hvwin http://10.0.2.100:%d/hvwin' % PORT, 60)
    cmd(m, 'chmod +x /tmp/hvwin', 30)
    mark = m.mark()
    m.type('k kcmd vm exec /tmp/hvwin\n')
    m.expect(r'\[wl\] window', 30, 'no window came from the guest', after=mark)
    m.expect(r'hvwin: mapped', 30, 'the client did not map its window', after=mark)
    m.expect(r'@@guest exit 0', 15, 'the client failed', after=mark)
    m.expect(r'@@end', 10, 'the client did not end', after=mark)


TESTS = {'hvwin': hvwin}
