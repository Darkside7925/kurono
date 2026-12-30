# kos driver restart on the sound container (sndhda)
import time
from klib import Bad, term_cold
from drvhelp import run


def test(t):
    """the sndhda container restarts and its stream clock answers again"""
    term_cold(t)
    time.sleep(0.8)
    end = time.time() + 30
    while 'container attached the PCM ring' not in t.m.text():
        if time.time() > end:
            raise Bad('the sound container never attached its PCM ring')
        time.sleep(0.5)
    out = run(t.m, 'kos driver list | grep sndhda')
    if 'running' not in out:
        raise Bad('sndhda is not shown as running: ' + out[:250])
    before = t.m.text().count('container attached the PCM ring')
    mark = t.m.mark()
    out = run(t.m, 'kos driver restart sound --wait 15')
    if 'restarted' not in out:
        raise Bad('sndhda did not restart: ' + out[:300])
    if t.m.wait(r'\[admin\] prompt', 0.2, mark):
        raise Bad('a sound restart asked for an administrator')
    end = time.time() + 20
    while t.m.text().count('container attached the PCM ring') <= before:
        if time.time() > end:
            raise Bad('the restarted sound container never attached its PCM ring')
        time.sleep(0.5)
    out = run(t.m, 'kos driver list | grep sndhda')
    if 'running' not in out:
        raise Bad('sndhda is not running after the restart: ' + out[:250])


STATE, BUDGET = 'drvsnd', 160
