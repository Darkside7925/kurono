import os, subprocess, threading, time
from klib import Bad
from states import PORT
STATE = 'gterm'
BUDGET = 240
HERE = os.path.dirname(os.path.realpath(__file__))


def client():
    out = HERE + '/../web/int1'
    src = HERE + '/../data/int1.c'
    if not os.path.exists(out) or os.path.getmtime(out) < os.path.getmtime(src):
        tmp = '%s.%d' % (out, threading.get_ident())
        subprocess.check_call(['musl-gcc', '-static', '-s', '-Os', '-o', tmp, src])
        os.replace(tmp, out)


def guestint1(t):
    """icebp in a guest without the hypervisor: type 5 #DB with its length, and dr6 is passed to the guest"""
    client()
    m = t.m
    mark = m.mark()
    m.type('k kguest start alpine\n')
    m.expect(r'\[vmhost\] guest running', 300, 'the guest did not start', after=mark)
    m.expect(r'@@', 300, 'no output from kguest start', after=mark)
    time.sleep(0.3)
    mark = m.mark()
    m.type("k kguest exec 'wget -q -O /tmp/int1 http://10.0.2.100:%d/int1; chmod +x /tmp/int1; /tmp/int1 200'\n" % PORT)
    m.expect(r'int1 ok', 60, 'icebp was not handled in the guest without the hypervisor', after=mark)
    m.expect(r'@@end', 10, after=mark)


TESTS = {'guestint1': guestint1}
