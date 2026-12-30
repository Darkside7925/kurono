# a touchpad driver whose interrupt was lost can be force-restarted
import time
from klib import Bad, term_cold
from drvhelp import run
from swapdrv import moved


def test(t):
    """kos driver restart touchpad --force works after a lost pad interrupt"""
    term_cold(t)
    time.sleep(0.8)
    t.m.expect(r'the next interrupt gets lost', 30, 'the simulated touchpad lost nothing')
    time.sleep(1.0)
    log = t.m.text()
    mark = len(log)
    out = run(t.m, 'kos driver restart touchpad --force --wait 15')
    if 'restarted' not in out:
        raise Bad('the touchpad did not restart: ' + out[:300])
    log2 = t.m.text()[mark:]
    if 'force restart, killing the container' not in log2 or 'i2c controller reset' not in log2:
        raise Bad('no force kill and controller reset: ' + log2[-400:])
    moved(t, None, 'after the force restart')


STATE, BUDGET = 'deafpad', 120
