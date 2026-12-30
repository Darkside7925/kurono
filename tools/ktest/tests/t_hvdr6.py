import os, subprocess, threading, time
from klib import Bad
from states import PORT
STATE = 'hvalp'
BUDGET = 150
HERE = os.path.dirname(os.path.realpath(__file__))


def client():
    out = HERE + '/../web/guestdr6'
    src = HERE + '/../data/guestdr6.c'
    if not os.path.exists(out) or os.path.getmtime(out) < os.path.getmtime(src):
        tmp = '%s.%d' % (out, threading.get_ident())
        subprocess.check_call(['musl-gcc', '-static', '-s', '-Os', '-o', tmp, src])
        os.replace(tmp, out)


def run(m, cmd, timeout=30):
    mark = m.mark()
    m.type('k kcmd vm exec ' + cmd + '\n')
    m.expect(r'@@guest exit 0', timeout, 'failed: ' + cmd, after=mark)
    m.expect(r'@@end', 10, after=mark)
    return mark


def hvdr6(t):
    """a single step in a guest beside the hypervisor: the qualification reaches dr6"""
    client()
    m = t.m
    run(m, 'wget -q -O /tmp/guestdr6 http://10.0.2.100:%d/guestdr6' % PORT, 60)
    run(m, 'chmod +x /tmp/guestdr6', 30)
    time.sleep(0.2)
    mark = m.mark()
    m.type('k kcmd vm exec /tmp/guestdr6\n')
    m.expect(r'guestdr6 ok', 60, 'the guest dr6 did not carry the debug bits after the single step', after=mark)
    m.expect(r'@@guest exit 0', 15, after=mark)
    m.expect(r'@@end', 10, after=mark)


TESTS = {'hvdr6': hvdr6}
