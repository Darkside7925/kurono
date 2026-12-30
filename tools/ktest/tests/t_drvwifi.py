# kos driver restart on the simulated wi-fi family, while associated
import time
from klib import Bad, term_cold
from drvhelp import run
from t_swap import G
from swapdrv import join


def test(t):
    """the wi-fi driver restarts while joined and can join again"""
    term_cold(t)
    time.sleep(0.8)
    g = G(t)
    join(g)
    mark = t.m.mark()
    out = run(t.m, 'kos driver restart wifi --wait 15')
    if 'restarted' not in out:
        raise Bad('wifi did not restart: ' + out[:300])
    if t.m.wait(r'\[admin\] prompt', 0.2, mark):
        raise Bad('a wifi restart asked for an administrator')
    out = run(t.m, 'kos driver list | grep hwsim')
    if 'running' not in out:
        raise Bad('hwsim is not running after its restart: ' + out[:250])
    join(g)


STATE, BUDGET = 'wificmd', 240
