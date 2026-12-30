# kos driver restart on the touchpad family: running, crashed three times, during use, twenty times
import time, re
from klib import Bad, term_cold
from drvhelp import run, stats, row
from swapdrv import moved
from t_swap import G


def wait_running(m, family, secs=30):
    end = time.time() + secs
    while True:
        out = run(m, 'kos driver list | grep %s' % family)
        if 'running' in out:
            return
        if time.time() > end:
            raise Bad('%s is not running: %s' % (family, out[:250]))
        time.sleep(0.5)


def wait_out_gave_up(m, secs=60):
    end = time.time() + secs
    while True:
        if re.search(r'i2chid FAILED after 2 restarts', m.text()):
            return
        if time.time() > end:
            raise Bad('the touchpad driver did not give up')
        time.sleep(0.5)


def touch_restart(t):
    """a running touchpad driver restarts cleanly, keeps moving the pointer and asks nobody"""
    term_cold(t)
    # the simulated finger taps when it is lifted early, and a tap on the wallpaper takes the keyboard away
    t.m.type('kos set set input.tap_click 0\n')
    time.sleep(1.5)
    time.sleep(0.8)
    wait_running(t.m, 'i2chid')
    moved(t, None, 'before the restart')
    mark = t.m.mark()
    out = run(t.m, 'kos driver restart touchpad --wait 15')
    if 'restarted' not in out:
        raise Bad('touchpad did not restart: ' + out[:300])
    if 'running, but the touchpad has not answered yet: touch it' in out:
        # the simulator keeps sending reports; it must have answered
        raise Bad('the touchpad did not answer after its restart')
    if t.m.wait(r'\[admin\] prompt', 0.2, mark):
        raise Bad('a touchpad restart asked for an administrator')
    moved(t, None, 'after the restart')
    out = run(t.m, 'kos driver list | grep i2chid')
    if 'running' not in out:
        raise Bad('touchpad row is not running after the restart: ' + out[:250])


def touch_crash(t):
    """a driver that crashed three times (gave up) is started again by kos driver restart touchpad"""
    term_cold(t)
    # the simulated finger taps when it is lifted early, and a tap on the wallpaper takes the keyboard away
    t.m.type('kos set set input.tap_click 0\n')
    time.sleep(1.5)
    time.sleep(0.8)
    m = t.m
    wait_running(m, 'i2chid')
    g = G(t)
    end = time.time() + 60
    while not re.search(r'i2chid FAILED after 2 restarts', m.text()):
        if time.time() > end:
            raise Bad('the touchpad driver did not give up')
        g.sh('sh -c "kill -9 $(pidof i2chid) 2>/dev/null; true"')
        time.sleep(1.0)
    out = run(m, 'kos driver list | grep i2chid')
    if 'gave up' not in out:
        raise Bad('the gave-up driver is not shown as gave up: ' + out[:250])
    out = run(m, 'kos driver restart touchpad --wait 15')
    if 'restarted' not in out:
        raise Bad('a gave-up touchpad cannot be restarted: ' + out[:300])
    moved(t, None, 'after restarting a crashed driver')


def touch_twenty(t):
    """twenty restarts of the touchpad leave no grants, vectors, rows or frames behind"""
    term_cold(t)
    # the simulated finger taps when it is lifted early, and a tap on the wallpaper takes the keyboard away
    t.m.type('kos set set input.tap_click 0\n')
    time.sleep(1.5)
    time.sleep(0.8)
    wait_running(t.m, 'i2chid')
    # warm up one restart so caches and the first process image are in place
    out = run(t.m, 'kos driver restart touchpad --wait 15')
    if 'restarted' not in out:
        raise Bad('warm-up restart failed: ' + out[:300])
    time.sleep(0.5)
    a = stats(t.m)
    deadline = time.time() + 180
    for i in range(20):
        if time.time() > deadline:
            raise Bad('20 restarts took too long at restart %d' % (i + 1))
        out = run(t.m, 'kos driver restart touchpad --wait 10', 12)
        if 'restarted' not in out:
            raise Bad('restart %d failed: %s' % (i + 1, out[:300]))
    time.sleep(1.0)
    b = stats(t.m)
    for k in ('containers', 'grants', 'vectors', 'aliases'):
        if a.get(k) != b.get(k):
            raise Bad('%s leaked over 20 restarts: %s -> %s' % (k, a, b))
    if a.get('free', 0) - b.get('free', 0) > 1024:
        raise Bad('frames leaked over 20 restarts: %s -> %s' % (a, b))


STATE, BUDGET = 'swaptouch', {'drv_touch_restart': 120, 'drv_touch_crash': 180, 'drv_touch_twenty': 300}
TESTS = {'drv_touch_restart': touch_restart, 'drv_touch_crash': touch_crash, 'drv_touch_twenty': touch_twenty}
