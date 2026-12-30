# an unmodified linux network driver (e1000e) carries downloads with its buffers above 4 gb (KTEST_MEM=6G)
# and with buffer pieces refused.
import os, re
from klib import Bad, NotRun
from states import PORT
STATE = 'dmahigh'
BUDGET = 120


def _load(t, took='e1000e (taken'):
    m = t.m
    web = os.path.dirname(os.path.realpath(__file__)) + '/../web'
    if not os.path.exists(web + '/dma16m.bin'):
        open(web + '/dma16m.bin', 'wb').write(os.urandom(16 << 20))
    import hashlib
    want = hashlib.md5(open(web + '/dma16m.bin', 'rb').read()).hexdigest()
    log = open(t.state + '/boot.log', errors='replace').read()
    if took not in log and took.replace('taken', 'started') not in log:
        raise NotRun('the container did not take the card')
    for i in range(3):
        mark = m.mark()
        m.type('curl -s -m 60 -o /tmp/d http://10.0.2.100:%d/dma16m.bin; k md5sum /tmp/d\n' % PORT)
        r = m.expect(r'@@([0-9a-f]{32}) ', 70, 'download %d' % i, after=mark)
        if r.group(1) != want:
            raise Bad('download %d arrived changed' % i)
    return log + m.text()


def high(t):
    """three downloads through driver buffers above 4 gb arrive unchanged"""
    log = _load(t)
    r = re.findall(r'\[kldb\] buffer above 4 gb for [^\n]*kb=256\b', log)
    if not r:
        raise NotRun('no buffer lies above 4 gb: KTEST_MEM=6G')
    t.note += ' ' + r[0][7:]


def refused(t):
    """every third buffer piece refused: the driver goes on and the downloads arrive unchanged"""
    log = _load(t)
    r = re.findall(r'\[kldb\] no device buffer for [^\n]*', log)
    if not r:
        raise Bad('nothing was refused')
    t.note += ' ' + r[-1][7:]


TESTS = {'dmahigh': high}
