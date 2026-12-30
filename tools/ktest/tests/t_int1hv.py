import os, subprocess, threading
from klib import Bad
from states import PORT
STATE = 'hvterm'
BUDGET = 60
FAULTS_HANDLED = True   # SIGTRAP is the result, [usrflt] handled by the program is expected
HERE = os.path.dirname(os.path.realpath(__file__))


def client():
    out = HERE + '/../web/int1'
    src = HERE + '/../data/int1.c'
    if not os.path.exists(out) or os.path.getmtime(out) < os.path.getmtime(src):
        tmp = '%s.%d' % (out, threading.get_ident())
        subprocess.check_call(['musl-gcc', '-static', '-s', '-Os', '-o', tmp, src])
        os.replace(tmp, out)


def int1(t):
    """icebp at cpl 3 in kurono under the hypervisor"""
    client()
    m = t.m
    mark = m.mark()
    m.type('curl -so /tmp/int1 http://10.0.2.100:%d/int1; chmod +x /tmp/int1; k /tmp/int1\n' % PORT)
    m.expect(r'int1 ok', 20, 'icebp was not handled', after=mark)
    m.expect(r'@@end', 10, after=mark)


TESTS = {'int1hv': int1}
