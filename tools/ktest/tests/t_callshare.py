import os, re, shutil, time, glob
import callrig
from klib import Bad
STATE = None
BUDGET = 320
HUNT_ONLY = True      # they boot from nothing: run them by name


def _share(t, whole):
    c = callrig.Call(t, 'share.html', camera=None)
    m = t.m = c.m
    m.expect(r'kshr ready', 150, 'firefox did not open the page')
    time.sleep(3)
    m.click(640, 500)
    # firefox asks first, then the portal starts and Kurono's picker opens (its Share button is blue)
    seen, end = {}, time.time() + 40
    while time.time() < end:
        time.sleep(1.5)
        if callrig.blue(m, 806, 737) and callrig.blue(m, 852, 737):
            break
        callrig.answer(c, seen)
    time.sleep(1.5)
    if whole:
        m.click(256, 365)                # the whole screen's picture
        time.sleep(1)
    m.click(829, 737)                    # Share
    m.expect(r'kshr waiting-stop', 40, 'no shared picture: ' + ' | '.join(c.titles(r'kshr [^\n]*')))
    time.sleep(1)
    shots = os.environ.get('KTEST_SHOTS')
    if shots:
        m.snap('live')
        for f in glob.glob(m.d + '/live*'):
            shutil.copy(f, shots + ('/screen_' if whole else '/window_') + os.path.basename(f))
    # Kurono's own stop: the button in the live mark at the top of the screen
    stop = os.environ.get('KTEST_STOPXY', '961,15')
    if stop:
        x, y = (int(v) for v in stop.split(','))
        m.click(x, y)
    done = m.wait(r'kshr done', 30)
    lines = list(dict.fromkeys(c.titles(r'kshr [^\n]*')))
    t.note = ' | '.join(l[5:] for l in lines)
    return lines, done


def _judge(t, lines, surface):
    v = next((l for l in lines if l.startswith('kshr video')), None)
    got = v and re.search(r'size=(\d+)x(\d+) fps=([\d.]+) surface=(\w+)', v)
    if not got or float(got[3]) < 5:
        raise Bad(t.note)
    if not any('ended-by-system' in l or 'state=ended' in l for l in lines):
        raise Bad('Kurono\'s stop did not end the track: ' + t.note)


def share_window(t):
    """getDisplayMedia through Kurono's picker: one window, then Kurono stops it"""
    lines, _ = _share(t, False)
    _judge(t, lines, 'window')


def share_screen(t):
    """the same with the whole screen"""
    lines, _ = _share(t, True)
    _judge(t, lines, 'monitor')


TESTS = {'share_window': share_window, 'share_screen': share_screen}
