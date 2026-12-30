import os, re, subprocess
from klib import Bad
_T = os.path.dirname(os.path.realpath(__file__)) + '/..'
if os.path.exists('/usr/bin/musl-gcc'):   # built next to the pages the guest can fetch
    subprocess.run(['musl-gcc', '-O1', '-static', '-o', _T + '/web/lowmap', _T + '/../mmtest/lowmap.c'], check=True)
STATE = 'term'
FAULTS_HANDLED = True   # the program faults on purpose and catches it
BUDGET = 90


def _kernel(m, mark):
    # the frames of the kernel must not even come up for a free
    r = re.findall(r'refused the free of a reserved frame[^\n]*', m.text()[mark:])
    if r:
        raise Bad('the kernel was asked to free its own frames: ' + r[0])


def test(t):
    """maps, mprotect and munmap at low addresses leave the frames behind them alone (tools/mmtest/lowmap.c)"""
    m = t.m
    mark = m.mark()
    m.type('curl -so /tmp/lowmap http://10.0.2.100:%d/lowmap; chmod +x /tmp/lowmap; k /tmp/lowmap\n' % PORT)
    r = m.wait(r'lowmap (PASS|FAILED)[^\n]*', 75, mark)
    lines = re.findall(r'lowmap FAIL [^\n]*', m.text()[mark:])
    if not r or r.group(1) != 'PASS':
        raise Bad('; '.join(lines)[:400] or 'no answer')
    _kernel(m, mark)


def claude(t):
    """claude code started over and over, with other programs between: nothing falls over"""
    m = t.m
    mark = m.mark()
    for i in range(12):
        m.type('claude --version >/dev/null; git --version >/dev/null; ls -R /etc | sort | tail -1 >/dev/null; echo lowround%d > /dev/kmsg\n' % i)
        m.expect(r'\[kmsg\][^\n]*lowround%d\b' % i, 20, 'stopped in round %d' % i, after=mark)
    dead = re.findall(r'\[usrflt\] vec=[^\n]*', m.text()[mark:])
    if dead:
        raise Bad('%d programs died: %s' % (len(dead), dead[0]))
    _kernel(m, mark)


TESTS = {'lowmap': test, 'lowmap_claude': claude}
from states import PORT
