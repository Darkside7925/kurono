# device self-tests: the boot selftest log of the frozen state
import re
from klib import Bad

STATE = 'usbtest'
BUDGET = 20


def test(t):
    """the device self-tests pass without a failure"""
    log = open(t.state + '/boot.log', errors='replace').read()
    lines = [l for l in log.split('\n') if '[usbtest]' in l]
    bad = [l.strip() for l in lines if re.search(r': FAIL\b|FAILED', l)]
    if bad:
        raise Bad('; '.join(bad)[:300])
    want = ['usb keyboard unplug releases held keys: ok',
            'bulk wait past 16 foreign events: ok',
            'PollHID skips while controller lock is held: ok',
            'RescanForeign uses the gid\'s controller: ok',
            'hub port bringup stops after five failures: ok',
            'aligned usb allocations are freed: ok',
            'usb bridge set-alt endpoints: ok',
            'teardown keeps memory when disable slot fails: ok',
            'set-config keeps memory when deconfigure fails: ok',
            'hid layout parser PASSED']
    for w in want:
        if not any(w in l for l in lines):
            raise Bad('missing "' + w + '" in ' + ' | '.join(l.strip() for l in lines)[-300:])
    log2 = [l for l in log.split('\n') if '[usbtest2]' in l]
    if not any('serialize: PASS' in l for l in log2):
        raise Bad('usb lock exclusion failed: ' + ' | '.join(l.strip() for l in log2)[-300:])
    if not any('bulk wait past 4096 events: PASS' in l for l in log2):
        raise Bad('bulk wait did not pass 4096 foreign events: ' + ' | '.join(l.strip() for l in log2)[-300:])
    if not any('input lock during usb i/o: PASS' in l for l in log2):
        raise Bad('input lock waited for a usb transfer: ' + ' | '.join(l.strip() for l in log2)[-300:])
