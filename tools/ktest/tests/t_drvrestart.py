# a driver container that gave up can be started again without a restart,
# and the switch in Settings works at once.
import os, re, sys, time
sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
from klib import Bad, term_cold
from swapdrv import moved
from t_swap import G, expect_in


def state(g, want, secs, why):
    end = time.time() + secs
    while True:
        out = g.swap('list')
        if re.search('i2chid: ' + want, out):
            return
        if time.time() > end:
            raise Bad(why + ': ' + out.replace('\n', ' | ')[:300])
        time.sleep(0.5)


def test(t):
    """a touchpad driver that crashed three times comes back with `kld reload`, and with its switch"""
    term_cold(t)
    # the simulated finger taps when it is lifted early, and a tap on the wallpaper takes the keyboard away
    t.m.type('kos set set input.tap_click 0\n')
    time.sleep(1.5)
    m, g = t.m, G(t)
    state(g, 'running', 10, 'no touchpad driver')
    moved(t, g, 'at the start')
    mark = m.mark()
    end = time.time() + 60
    while not re.search(r'i2chid FAILED after 2 restarts', m.text()[mark:]):
        if time.time() > end:
            raise Bad('the driver did not give up')
        g.sh('sh -c "kill -9 $(pidof i2chid) 2>/dev/null; true"')
        time.sleep(1)
    out = g.sh('kcmd kld reload i2chid', 70)
    expect_in(out, r'new container running after \d+ ms', 'a driver that gave up cannot be started again')
    moved(t, g, 'after the start by hand')
    mark = m.mark()
    g.sh('kos set set input.touchpad_driver 0')
    m.expect(r'i2chid switched off, stopping', 5, 'the switch does nothing', after=mark)
    state(g, 'stopped', 10, 'the driver runs on, switched off')
    g.sh('kos set set input.touchpad_driver 1')
    m.expect(r'i2chid started again, its switch changed', 5, 'switched on and nothing starts', after=mark)
    state(g, 'running', 15, 'the driver does not come back')
    moved(t, g, 'after off and on')


STATE, BUDGET = 'swaptouch', 200
