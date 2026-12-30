# a driver whose boot job was skipped can be started by kos driver restart
import time
from klib import Bad, term_cold
from drvhelp import run, row


def test(t):
    """a never-started hwsim is shown and started by kos driver restart hwsim"""
    term_cold(t)
    time.sleep(0.8)
    if 'skipped by kurono.kld.skip' not in t.m.text():
        raise Bad('the boot runner did not skip hwsim')
    out = run(t.m, 'kos driver list | grep hwsim')
    if 'never started' not in out:
        raise Bad('hwsim is not shown as never started: ' + out[:250])
    out = run(t.m, 'kos driver restart hwsim --wait 15')
    if 'restarted' not in out:
        raise Bad('the never-started hwsim did not start: ' + out[:250])
    out = run(t.m, 'kos driver list | grep hwsim')
    if 'running' not in out:
        raise Bad('hwsim is not running after the restart: ' + out[:250])


STATE, BUDGET = 'drvskip', 120
