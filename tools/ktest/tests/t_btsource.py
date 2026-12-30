# bluetooth device-list checks from the devself boot self-test
from klib import Bad
STATE = 'devself'
BUDGET = 20


def test(t):
    """the bluetooth kernel device list evicts scanned devices (boot self test)"""
    log = open(t.state + '/boot.log', errors='replace').read()
    lines = [l for l in log.split('\n') if '[devself]' in l]
    if not any('bt device list evicts scanned devices: ok' in l for l in lines):
        raise Bad('bt device list evicts scanned devices did not report ok: ' +
                  ' | '.join(l.strip() for l in lines)[-300:])
