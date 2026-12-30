# windows hang off the screen: drag out on each side, check kos win list, bring back, no traces; snap only when rested
import re, time, shutil
from klib import Bad
STATE = 'term'
BUDGET = 90
SHOTS = '$HOME/kw/sedge_fast/shots'


def wins(m):
    mark = m.mark()
    m.type('k kos win list\n')
    m.expect(r'@@id[\s\S]*@@end', 10, 'kos win list did not finish', after=mark)
    out = {}
    for g in re.finditer(r'@@(\d+)\s+(\S+)\s+(yes\s+)?(-?\d+),(-?\d+)\s+(\d+)x(\d+)\s+([^\n]*?)(?=\s*@@|\n|$)', m.text()[mark:]):
        out[int(g[1])] = {'x': int(g[4]), 'y': int(g[5]), 'w': int(g[6]), 'h': int(g[7]), 'focus': bool(g[3]), 'title': g[8], 'line': g[0]}
    if not out:
        raise Bad('kos win list gave no window')
    return out


def one(m, name):
    for w in wins(m).values():
        if name.lower() in w['line'].lower():
            return w
    raise Bad('no window ' + name)


def btn(m, down):
    m.cmd('input-send-event', {'events': [{'type': 'btn', 'data': {'button': 'left', 'down': down}}]})
    time.sleep(0.05)


def drag(m, x0, y0, x1, y1, rest=0.0, steps=6):
    m.move(x0, y0); time.sleep(0.1)
    btn(m, True)
    for i in range(1, steps + 1):
        m.move(x0 + (x1 - x0) * i // steps, y0 + (y1 - y0) * i // steps); time.sleep(0.03)
    if rest:
        time.sleep(rest)
    btn(m, False)
    time.sleep(0.6)


def shot(m, name):
    import os
    os.makedirs(SHOTS, exist_ok=True)
    shutil.copy(m.snap(name), '%s/%s.png' % (SHOTS, name))


def grab(w):
    # the middle of the titlebar, or the part of it that is on screen
    l, r = max(w['x'] + 90, 8), min(w['x'] + w['w'] - 20, 1272)
    return (l + r) // 2, w['y'] + 12


def pull(m, name, to_x=None, to_y=None, **kw):
    w = one(m, name)
    gx, gy = grab(w)
    drag(m, gx, gy, gx if to_x is None else to_x, gy if to_y is None else to_y, **kw)
    n = one(m, name)
    print('   %s grab %d,%d to %s,%s: %d,%d %dx%d -> %d,%d %dx%d' % (name, gx, gy, to_x, to_y, w['x'], w['y'], w['w'], w['h'], n['x'], n['y'], n['w'], n['h']), flush=True)
    return w, n, gx, gy


def clean(a, b, box, what):
    # pixels of a part of the desktop no window covers now: the same as before the drags
    wa, _, ra = a
    x0, y0, x1, y1 = box
    n = sum(1 for y in range(y0, y1) for x in range(x0, x1) if ra[(y * wa + x) * 3:(y * wa + x) * 3 + 3] != b[2][(y * wa + x) * 3:(y * wa + x) * 3 + 3])
    if n > (x1 - x0) * (y1 - y0) // 200:
        raise Bad('a trace stayed on the screen %s: %d pixels differ in %s' % (what, n, box))


def checks(t, name, tag):
    m = t.m
    # make the window small enough to leave desktop on both sides
    w = one(m, name)
    if w['w'] > 800:
        gx = w['x'] + w['w'] // 2
        drag(m, gx, w['y'] + 12, gx, w['y'] + 60)
        w = one(m, name)
        print('   unpinned: %d,%d %dx%d' % (w['x'], w['y'], w['w'], w['h']), flush=True)
    home = one(m, name)
    # left
    w, n, gx, gy = pull(m, name, to_x=40)
    want = 40 - (gx - w['x'])
    if n['x'] >= 0 or abs(n['x'] - want) > 3 or n['w'] != w['w']:
        raise Bad('left: window at %d, wanted %d' % (n['x'], want))
    shot(m, tag + '_left')
    # it stays over a workspace switch and minimise
    m.key('meta_l', 'ctrl', 'right', hold=0.1); time.sleep(0.6)
    m.key('meta_l', 'ctrl', 'left', hold=0.1); time.sleep(0.8)
    m.key('meta_l', 'd', hold=0.1); time.sleep(0.8)
    m.key('meta_l', 'd', hold=0.1); time.sleep(1.0)
    k = one(m, name)
    if (k['x'], k['y'], k['w'], k['h']) != (n['x'], n['y'], n['w'], n['h']):
        raise Bad('it moved over workspace and minimise: %s -> %s' % (n['line'], k['line']))
    # far left: the grip stays
    w, n, gx, gy = pull(m, name, to_x=6)
    w, n, gx, gy = pull(m, name, to_x=6)
    if n['x'] + n['w'] < 80 or n['x'] + n['w'] > 200 or n['w'] != w['w']:
        raise Bad('far left: %s' % n['line'])
    # right
    w, n, gx, gy = pull(m, name, to_x=1260)
    w, n, gx, gy = pull(m, name, to_x=1270)
    if n['x'] + n['w'] <= 1280 or n['x'] > 1280 - 80 or n['w'] != w['w']:
        raise Bad('right: %s' % n['line'])
    shot(m, tag + '_right')
    # bottom
    w, n, gx, gy = pull(m, name, to_y=792)
    w, n, gx, gy = pull(m, name, to_y=792)
    if n['y'] + n['h'] <= 800 or n['y'] > 760:
        raise Bad('bottom: %s' % n['line'])
    shot(m, tag + '_bottom')
    # top: the bar stays under the menu bar
    w, n, gx, gy = pull(m, name, to_y=8)
    if n['y'] < 26:
        raise Bad('top: %s' % n['line'])
    # quick across the edge: no snap
    w = one(m, name)
    gx, gy = grab(w)
    m.move(gx, gy); time.sleep(0.1)
    btn(m, True)
    m.move(300, 300); time.sleep(0.15)
    m.move(0, 300); time.sleep(0.02)
    btn(m, False)
    time.sleep(0.6)
    n = one(m, name)
    if n['x'] >= 0 or n['w'] != w['w'] or n['h'] != w['h']:
        raise Bad('a quick drag to the edge snapped: %s' % n['line'])
    # resting at the edge: snap
    w, n, gx, gy = pull(m, name, to_x=0, to_y=300, rest=0.6)
    if n['x'] != 0 or n['w'] != 640:
        raise Bad('resting at the edge did not snap: %s' % n['line'])
    # pulled away it has its size again
    s = n
    drag(m, 300, s['y'] + 12, 560, s['y'] + 90)
    u = one(m, name)
    if u['w'] != w['w'] or u['h'] != w['h']:
        raise Bad('pulled from the snap it kept %dx%d, was %dx%d' % (u['w'], u['h'], w['w'], w['h']))


def offscreen(t):
    """a terminal goes off each side and comes back"""
    m = t.m
    checks(t, 'term', 'term')
    # traces: park the window on the right, out and back twice over the left half
    pull(m, 'term', to_x=1270)
    time.sleep(1.0)
    a = m.screen()
    n = one(m, 'term')
    box = (190, 60, min(n['x'] - 40, 700), 690)
    w, n2, gx, gy = pull(m, 'term', to_x=20)
    drag(m, 20, n2['y'] + 12, gx, gy)
    b = m.screen()
    shot(m, 'term_back')
    clean(a, b, box, 'after a window crossed it')
    if m.panics():
        raise Bad('fault: %s' % m.panics())
    t.note = 'left, right, bottom, top, keep, quick, rest, unpin, no trace ok'


TESTS = {'offscreen': offscreen}
