# a hanging driver is killed and restarted by kos driver restart --force
import time
from klib import Bad, term_cold
from drvhelp import run


def test(t):
    """kos driver restart touchpad --force kills the hanging driver and resets the i2c controller"""
    term_cold(t)
    time.sleep(0.8)
    mb = t.m.mark()
    t.m.expect(r'\[kld\] faultinject: hang now', 30, 'the touchpad driver did not hang')
    m2 = t.m.mark()
    out = run(t.m, 'kos driver restart touchpad --force --wait 15')
    if 'restarted' not in out:
        raise Bad('the hanging touchpad was not restarted: ' + out[:300])
    log = t.m.text()[m2:]
    if 'force restart, killing the container' not in log:
        raise Bad('the force path did not kill the container: ' + log[-300:])
    if 'reset device:' not in log:
        raise Bad('the device was not reset before the next start')
    if 'i2c controller reset' not in log:
        raise Bad('no i2c controller reset in the log: ' + log[-300:])


STATE, BUDGET = 'drvhang', 120
