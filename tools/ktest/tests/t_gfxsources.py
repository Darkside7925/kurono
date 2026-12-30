# graphics checks from the devself boot self-test
from klib import Bad
STATE = 'devself'
BUDGET = 20


def test(t):
    """the gpu probe and intel accel checks pass on the devself boot (boot self test)"""
    log = open(t.state + '/boot.log', errors='replace').read()
    lines = [l for l in log.split('\n') if '[devself]' in l and
             ('gpu probe' in l or 'intel accel' in l or 'amd gpu' in l)]
    want = ['[devself] gpu probe framebuffer bounds: ok',
            '[devself] intel accel output buffer cleared: ok',
            '[devself] amd gpu bar and registers: ok']
    bad = [l.strip() for l in lines if ': FAIL' in l]
    if bad:
        raise Bad('; '.join(bad)[:300])
    for w in want:
        if not any(w in l for l in lines):
            raise Bad('missing "' + w + '" in ' + ' | '.join(l.strip() for l in lines)[-300:])
