import os, subprocess, threading, time
from klib import Bad
from states import PORT
STATE = 'gterm'
BUDGET = 240
HERE = os.path.dirname(os.path.realpath(__file__))


def client():
    out = HERE + '/../web/guestdr6'
    src = HERE + '/../data/guestdr6.c'
    if not os.path.exists(out) or os.path.getmtime(out) < os.path.getmtime(src):
        tmp = '%s.%d' % (out, threading.get_ident())
        subprocess.check_call(['musl-gcc', '-static', '-s', '-Os', '-o', tmp, src])
        os.replace(tmp, out)


def guestdr6(t):
    """a single step in a guest without the hypervisor: dr6 carries BS"""
    client()
    m = t.m
    mark = m.mark()
    m.type('k kguest start alpine\n')
    m.expect(r'\[vmhost\] guest running', 300, 'the guest did not start', after=mark)
    m.expect(r'@@', 300, 'no output from kguest start', after=mark)
    time.sleep(0.3)
    mark = m.mark()
    m.type("k kguest exec 'wget -q -O /tmp/guestdr6 http://10.0.2.100:%d/guestdr6; chmod +x /tmp/guestdr6; /tmp/guestdr6'\n" % PORT)
    m.expect(r'guestdr6 ok', 90, 'the guest dr6 did not carry the debug bits', after=mark)
    m.expect(r'@@end', 10, after=mark)


TESTS = {'guestdr6': guestdr6}
