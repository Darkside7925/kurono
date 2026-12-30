import os
from klib import Bad, NotRun
STATE = 'privtest'
BUDGET = 20


def test(t):
    """the privacy self-tests: a foreign process in a group with an ended parent asks for itself"""
    p = t.state + '/boot.log'
    if not os.path.exists(p):
        raise NotRun('no boot log in ' + t.state)
    log = open(p, errors='replace').read()
    lines = [l.split('] ', 1)[-1].strip() for l in log.split('\n') if '[privacytest]' in l]
    failed = [l for l in lines if ': FAIL' in l]
    t.note = '; '.join(failed[:6]) or (lines[-1] if lines else 'no result')
    if '[privacytest] ALL PASS' not in log:
        raise Bad(t.note)
