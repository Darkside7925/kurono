import os, subprocess, threading
from klib import Bad
from states import PORT
STATE = 'hvdwatch'
BUDGET = 90
HERE = os.path.dirname(os.path.realpath(__file__))


def client():
    out = HERE + '/../web/dbghit'
    src = HERE + '/../data/dbghit.c'
    if not os.path.exists(out) or os.path.getmtime(out) < os.path.getmtime(src):
        tmp = '%s.%d' % (out, threading.get_ident())
        subprocess.check_call(['musl-gcc', '-static', '-s', '-Os', '-o', tmp, src])
        os.replace(tmp, out)


def hvdbgw(t):
    """kurono's own hardware write watchpoint fires under the hypervisor"""
    client()
    m = t.m
    mark = m.mark()
    m.type('curl -so /tmp/dbghit http://10.0.2.100:%d/dbghit; chmod +x /tmp/dbghit; k /tmp/dbghit\n' % PORT)
    m.expect(r'\[dbgw\] write va=0x0*2[aA]0000000000 val=0x80000000', 20, 'the watchpoint did not fire under the hypervisor', after=mark)
    m.expect(r'@@dbghit done', 10, 'the watched program did not finish', after=mark)
    m.expect(r'@@end', 10, after=mark)


TESTS = {'hvdbgw': hvdbgw}
