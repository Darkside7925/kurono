# memory gets short on a normal start: the compressor (kmemx) is off, and no program finds an old page.
import os, re, subprocess
from klib import Bad
from states import PORT
_T = os.path.dirname(os.path.realpath(__file__)) + '/..'
if os.path.exists('/usr/bin/musl-gcc'):
    subprocess.run(['musl-gcc', '-O1', '-static', '-o', _T + '/web/squeeze', _T + '/../sysfuzz/squeeze.c'], check=True)
STATE = 'noask'
BUDGET = 70


def test(t):
    """under memory pressure nothing is compressed and every page holds what was written"""
    m = t.m
    mark = m.mark()
    m.type('curl -so /tmp/squeeze http://10.0.2.100:%d/squeeze; chmod +x /tmp/squeeze; k /tmp/squeeze 1250 35\n' % PORT)
    r = m.expect(r'@@squeeze (PASS|FAILED|NOT RUN)[^\n]*', 100, 'no answer', after=mark)
    n = [int(x) for x in re.findall(r'\[kmx(?:stat|bg)\][^\n]* in=(\d+)', m.text()[mark:])]
    t.note += ' ' + r.group(0)[2:] + '; pages compressed: %d' % (max(n) if n else 0)
    if 'PASS' not in r.group(0):
        raise Bad(t.note)
    if n and max(n) and not os.environ.get('KTEST_KMEMX'):
        raise Bad('the compressor worked although nobody turned it on:' + t.note)


TESTS = {'squeeze': test}
