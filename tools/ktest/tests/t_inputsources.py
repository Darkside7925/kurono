# ps/2 input checks from the devself boot self-test
from klib import Bad
STATE = 'devself'
BUDGET = 20


def test(t):
    """the input path self-tests pass on the devself boot (boot self test)"""
    log = open(t.state + '/boot.log', errors='replace').read()
    lines = [l for l in log.split('\n') if '[devself]' in l and
             ('keyboard' in l or 'mouse' in l)]
    want = ['[devself] keyboard set1 f0: ok',
            '[devself] keyboard translation readback: ok',
            '[devself] mouse flush usb absolute without ps2: ok',
            '[devself] mouse config across resume reinit: ok']
    bad = [l.strip() for l in lines if ': FAIL' in l]
    if bad:
        raise Bad('; '.join(bad)[:300])
    for w in want:
        if not any(w in l for l in lines):
            raise Bad('missing "' + w + '" in ' + ' | '.join(l.strip() for l in lines)[-300:])
