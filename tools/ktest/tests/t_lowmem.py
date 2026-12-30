# KTEST_MEM=6G (or more): memory below 4 gb is kept for cards that need it
import re
from klib import Bad, NotRun
STATE = 'lowmem'
BUDGET = 60


def _lines(t):
    m = t.m
    m.wait(r'lowtest full: [^\n]*(PASS|FAIL)|lowtest NOT RUN', 40)
    try:
        log = open(t.state + '/boot.log', errors='replace').read()
    except OSError:
        log = ''
    r = re.findall(r'\[kldb\] lowtest [^\n]*', log + m.text())
    if not r or 'NOT RUN' in r[0]:
        raise NotRun('no memory above 4 gb: KTEST_MEM=6G')
    r = list(dict.fromkeys(r))
    t.note += ' ' + ' | '.join(x[15:].strip() for x in r)
    return r


def test(t):
    """a driver gets its 32 bit buffers with the memory used up, and a kernel swap its piece"""
    bad = [x for x in _lines(t) if 'PASS' not in x]
    if bad:
        raise Bad(bad[0])


TESTS = {'lowmem': test}
