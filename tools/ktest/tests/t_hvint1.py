import os, subprocess, threading, time, re
from klib import Bad
from states import PORT
STATE = 'hvalp'
BUDGET = 90
HERE = os.path.dirname(os.path.realpath(__file__))


def client():
    out = HERE + '/../web/int1'
    src = HERE + '/../data/int1.c'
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


def hvint1(t):
    """icebp in a guest beside the hypervisor: type 5 #DB comes back with its instruction length, and a #DB loop does not flood the log"""
    client()
    m = t.m
    run(m, 'wget -q -O /tmp/int1 http://10.0.2.100:%d/int1' % PORT, 60)
    run(m, 'chmod +x /tmp/int1', 30)
    time.sleep(0.2)
    mark = m.mark()
    m.type('k kcmd vm exec /tmp/int1\n')
    m.expect(r'int1 ok', 30, 'icebp killed the guest or was lost', after=mark)
    m.expect(r'@@guest exit 0', 15, 'the guest program did not finish', after=mark)
    m.expect(r'@@end', 10, after=mark)
    time.sleep(0.2)
    before = m.text().count('VMExit: Exception vector=')
    mark = m.mark()
    m.type('k kcmd vm exec /tmp/int1 2000\n')
    m.expect(r'int1 ok', 60, 'the icebp loop did not finish', after=mark)
    m.expect(r'@@guest exit 0', 15, 'the loop program failed', after=mark)
    m.expect(r'@@end', 10, after=mark)
    flooded = m.text().count('VMExit: Exception vector=') - before
    if flooded > 20:
        raise Bad('a guest #DB loop flooded the log with %d lines' % flooded)


TESTS = {'hvint1': hvint1}
