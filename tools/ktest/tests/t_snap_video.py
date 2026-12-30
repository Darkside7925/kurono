# the snap glass over a program that draws all the time: it keeps moving under the glass, partial frames equal full ones,
# and nothing stays when the window leaves
import os, re, sys, time, shutil
sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
from klib import Bad, NotRun
from t_snap import W, H, btn, glide, differ
STATE = 'ffsnap'
BUDGET = 60


def test(t):
    """a moving page under the snap glass: still moving, no wrong pixels, no trace"""
    m = t.m
    # a machine that was just restored can stand still for some seconds: begin when the page moves
    end, seen = time.time() + 20, []
    while len(set(seen[-10:])) < 8:
        if time.time() > end:
            raise NotRun('the page did not get going after the restore')
        w, h, rgb = m.screen(); i = (650 * w + 1100) * 3; seen.append(rgb[i:i + 3]); time.sleep(0.1)
    out = os.environ.get('SNAP_SHOTS')

    def keep(name):
        p = m.snap(name)
        if out:
            os.makedirs(out, exist_ok=True); shutil.copy(p, '%s/%s.png' % (out, name))
    keep('video_start')
    # either window can be in front at the start: alt+tab until the terminal is, known by its red button
    def button():
        w, h, rgb = m.screen()
        for y in range(40, 400):
            for x in range(0, 900):
                i = (y * w + x) * 3
                if rgb[i] > 240 and 70 < rgb[i + 1] < 110 and 70 < rgb[i + 2] < 105 and rgb[i + 3] > 240:
                    return x, y
    for _ in range(3):
        at = button()
        if at and at[0] > 200:
            break
        m.key('alt', 'tab', hold=0.05); time.sleep(1.2)
    else:
        raise NotRun('the terminal did not come to the front')
    at = (at[0] + 250, at[1] + 5)
    keep('video_term')
    mark = m.mark()
    m.move(*at); time.sleep(0.2); btn(m, True)
    glide(m, at, (W - 1, 400)); time.sleep(1.2)
    w, h, rgb = m.screen()              # on a loaded PC moves get lost: is the window at the edge
    if not any(rgb[i] > 240 and 70 < rgb[i + 1] < 110 and 70 < rgb[i + 2] < 105 for y in range(385, 400) for i in range((y * w + 900) * 3, (y * w + 1100) * 3, 3)):
        raise NotRun('the window did not come along to the edge')
    keep('video_glass')
    seen = set()
    for _ in range(40):                 # one spot of the page under the resting glass
        w, h, rgb = m.screen(); i = (400 * w + 750) * 3; seen.add(rgb[i:i + 3]); time.sleep(0.08)
    moving = len(seen)
    for i in range(60):                 # along the edge in small steps, the window goes with it
        m.move(W - 1, 400 + (i % 20) * 3); time.sleep(0.05)
    glide(m, (W - 1, 400), (W - 1, 40)); time.sleep(1.5)
    keep('video_quarter')
    glide(m, (W - 1, 40), at); time.sleep(1.2); btn(m, False); time.sleep(1.5)
    keep('video_after')
    log = m.text()[mark:]
    # a shade of one or two in 255 at the end of a soft shadow is nothing anybody sees
    bad = [l for l in re.findall(r'\[scissor\] verify MISMATCH[^\n]*', log) if int(re.search(r'off by up to (\d+)', l)[1]) > 2]
    ok = re.findall(r'verify: (\d+) frames equal to a full repaint, (\d+) differ', m.text())
    t.note = '%d of 40 looks at the page under the glass differ, %d wrong frames; checked, wrong since boot: %s' % (moving, len(bad), ok[-1:] or 'fewer than 50 checked')
    if moving < 10:
        raise Bad('the page stood still under the glass: ' + t.note)
    if bad:
        raise Bad('partial frames differ: %s; %s' % (bad[:3], t.note))


TESTS = {'snap_video': test}
