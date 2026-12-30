import os, re
from klib import Bad, NotRun
STATE = 'ffbad'
BUDGET = 25


def test(t):
    """the provided wrong FFNEXT.TAR is not used: firefox 140 starts"""
    p = t.state + '/boot.log'
    if not os.path.exists(p):
        raise NotRun('no boot log')
    log = open(p, errors='replace').read()
    v = re.search(r'\[fftl\] firefox (\d+) profile (\S+)', log)
    if not v:
        raise Bad('no firefox version line')
    t.note = 'firefox %s, profile %s' % v.groups()
    if v.group(1) != '140' or v.group(2) != 'kurono.default':
        raise Bad('the wrong package was used: ' + t.note)
    if 'FFNEXT.TAR does not match its pinned' not in log:
        raise Bad('no reason in the log: ' + t.note)
