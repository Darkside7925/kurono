# this test covers window snapping: edges after a rest, corners, the strip of layouts, and the
# offer that fills the rest. It also checks super+arrows, that no trace is left when the window
# leaves, and what it costs. The version with snapping turned off is in t_snap_off.py.
import re, time
from klib import Bad
STATE = 'term'
ALONE = {'snapperf'}      # judges speed or timing: runs when nothing else does
BUDGET = {'snap_zones': 90, 'snap_offer': 45, 'snapperf': 60}
W, H = 1280, 800
THIRD = W // 3


def wins(m):
    mark = m.mark()
    m.type('k kos win list\n')
    m.expect(r'@@id[\s\S]*@@end', 10, 'kos win list did not finish', after=mark)
    out = [dict(x=int(a), y=int(b), w=int(c), h=int(d), title=t.strip()) for a, b, c, d, t in
           re.findall(r'@@\d+\s+\S+\s+(?:yes\s+)?(-?\d+),(-?\d+)\s+(\d+)x(\d+)\s+([^\n@]*)', m.text()[mark:])]
    if not out:
        raise Bad('kos win list gave no window')
    return out


def win(m, name='Terminal'):
    for w in wins(m):
        if name in w['title']:
            return w
    raise Bad('no window ' + name)


def btn(m, down):
    m.cmd('input-send-event', {'events': [{'type': 'btn', 'data': {'button': 'left', 'down': down}}]})
    time.sleep(0.04)


def glide(m, a, b, steps=8, gap=0.015):
    for i in range(1, steps + 1):
        m.move(a[0] + (b[0] - a[0]) * i // steps, a[1] + (b[1] - a[1]) * i // steps)
        time.sleep(gap)


def grip(w):
    return min(max(w['x'] + w['w'] // 2, 100), W - 30), w['y'] + 14


def drag(m, *points, rest=0.35, settle=0.8, look=True):
    """take the terminal at its title bar, over the points, rest there, let go; its rect after that"""
    at = grip(win(m))
    m.move(*at); time.sleep(0.08); btn(m, True)
    for p in points:
        glide(m, at, p); at = p
        time.sleep(rest)
    btn(m, False); time.sleep(settle)
    return win(m) if look else None      # looking types into the terminal, which sends an offer away


def cell(tile, u0, u1, v0=0, v1=12, top=27):
    """the middle of a cell of the strip, as ui/snap_assist.cpp lays it out at this width"""
    tw, th, gap, pad = 76, 47, 10, 10
    x = (W - (6 * tw + 5 * gap + 2 * pad)) // 2 + pad + tile * (tw + gap)
    return int(x + (u0 + u1) / 2 * tw / 12), int(top + 8 + pad + (v0 + v1) / 2 * th / 12)


def want(what, g, x, w, y=None, h=None):
    if abs(g['x'] - x) > 2 or abs(g['w'] - w) > 2 or (y is not None and abs(g['y'] - y) > 2) or (h is not None and abs(g['h'] - h) > 2):
        raise Bad('%s: got %d,%d %dx%d, wanted x %d w %d y %s h %s' % (what, g['x'], g['y'], g['w'], g['h'], x, w, y, h))


def differ(a, b, box):
    from PIL import Image, ImageChops
    ia, ib = (Image.frombytes('RGB', s[:2], s[2]).crop(box) for s in (a, b))
    return ImageChops.difference(ia, ib).convert('L').point(lambda v: 255 if v > 6 else 0).histogram()[255]


def zones(t):
    m = t.m
    home = win(m)
    full = drag(m, (W // 2, 0))
    top, high = full['y'], full['h']
    want('top edge', full, 0, W)
    want('left edge', drag(m, (W // 2, 300), (0, 400)), 0, W // 2, top, high)
    want('right edge', drag(m, (W // 2, 300), (W - 1, 400)), W // 2, W // 2, top, high)
    want('upper left corner', drag(m, (W // 2, 300), (0, 40)), 0, W // 2, top, high // 2)
    want('down the right edge into its corner', drag(m, (W // 2, 300), (W - 1, 400), (W - 1, H - 30), rest=0.3), W // 2, W // 2, top + high // 2)
    # a flick to the edge and away in the same move is only a move
    g = drag(m, (W // 2, 300)); at = grip(g)
    m.move(*at); time.sleep(0.08); btn(m, True); glide(m, at, (300, 300)); m.move(0, 300); time.sleep(0.02); btn(m, False); time.sleep(0.6)
    n = win(m)
    if (n['w'], n['h']) != (g['w'], g['h']):
        raise Bad('a flick past the edge snapped: %s' % n)
    drag(m, (W // 2, 200))
    # moved about below the handle, at the height of the strip: no strip, no snap
    n = drag(m, (W // 2 - 40, 260), (W // 2 - 40, top + 74))
    if n['w'] != g['w']:
        raise Bad('a window put down near the top snapped: %s' % n)
    for name, at, x, w, y, h in (
            ('half', cell(0, 6, 12, top=top), W // 2, W // 2, top, high),
            ('two thirds left', cell(1, 0, 8, top=top), 0, 2 * THIRD, top, high),
            ('a third right of them', cell(1, 8, 12, top=top), 2 * THIRD, W - 2 * THIRD, top, high),
            ('two thirds right', cell(2, 4, 12, top=top), THIRD, W - THIRD, top, high),
            ('middle third', cell(3, 4, 8, top=top), THIRD, THIRD, top, high),
            ('upper quarter beside a half', cell(4, 6, 12, 0, 6, top=top), W // 2, W // 2, top, high // 2),
            ('lower left quarter', cell(5, 0, 6, 6, 12, top=top), 0, W // 2, top + high // 2, high - high // 2)):
        want('strip, ' + name, drag(m, (W // 2 - 40, 260), (W // 2, top + 20), at, rest=0.25), x, w, y, h)
    # it grows over several frames, and leaves nothing behind
    drag(m, (W - 260, 330)); time.sleep(0.5)
    a = m.screen()
    g = win(m); at = grip(g)
    m.move(*at); time.sleep(0.1); btn(m, True)
    glide(m, at, (W - 1, 420)); seen, last = [], m.screen()
    for _ in range(14):
        s = m.screen(); seen.append(differ(last, s, (W // 2 + 10, 34, W // 2 + 260, 380))); last = s; time.sleep(0.012)
    time.sleep(0.4)
    glide(m, (W - 1, 420), at); time.sleep(0.9); btn(m, False); time.sleep(0.8)
    b = m.screen()
    if sum(1 for v in seen if v) < 2:      # a glass that jumps changes the picture once
        raise Bad('the glass did not move over several frames: %s' % seen)
    n = differ(a, b, (200, 60, max(g['x'] - 60, 260), 640))
    if n > 60:
        raise Bad('a trace stayed after the window left the edge: %d pixels' % n)
    # super and the arrows walk half, two thirds, one third on each side; a short press counts
    for arrow, steps in (('left', ((0, W // 2), (0, 2 * THIRD), (0, THIRD), (0, W // 2))),
                         ('right', ((W // 2, W // 2), (THIRD, W - THIRD), (2 * THIRD, W - 2 * THIRD), (W // 2, W // 2)))):
        for x, w in steps:
            m.key('meta_l', arrow, hold=0.02); time.sleep(0.5)
            want('super+' + arrow, win(m), x, w)
    m.key('meta_l', 'up', hold=0.02); time.sleep(0.5); want('super+up on a half', win(m), W // 2, W // 2, top, high // 2)
    m.key('meta_l', 'left', hold=0.02); time.sleep(0.5); want('super+left on a quarter', win(m), 0, W // 2, top, high // 2)
    t.note = 'edges, corners, flick, 7 cells of the strip, glass moved in %d of 14 looks, trace %d px, super+arrows' % (sum(1 for v in seen if v), n)


def offer(t):
    m = t.m
    mark = m.mark()
    m.type('k kos app launch files\n'); m.expect(r'@@launched files', 10, after=mark); time.sleep(2.0)
    # the terminal is under Files: raise it by its place in the dock's order, alt+tab
    m.key('alt', 'tab', hold=0.05); time.sleep(0.8)
    drag(m, (W // 2, 300), (W - 1, 400), settle=2.4, look=False)
    # the only other window lies as a card in the middle of the left half
    m.click(W // 4, 360); time.sleep(1.6)
    m.key('alt', 'tab', hold=0.05); time.sleep(0.8)
    both = wins(m)
    g, n = (next(w for w in both if s in w['title']) for s in ('Terminal', 'Files'))
    want('right edge', g, W // 2, W // 2)
    want('the card that was clicked', n, 0, W // 2, g['y'], g['h'])
    # escape sends an offer away and the other window keeps its place
    drag(m, (W // 2, 300), settle=0.6)
    drag(m, (W // 2, 320), (W - 1, 60), settle=2.0, look=False)
    m.key('esc'); time.sleep(1.0)
    k = win(m, 'Files')
    if (k['x'], k['w']) != (n['x'], n['w']):
        raise Bad('escape moved the other window: %s' % k)
    t.note = 'the card became the left half, escape sends the offer away'


def cost(t):
    """the middle frame of a drag that works the zones against one in open air"""
    m = t.m
    got = []
    for name, way in (('open air', [(500, 420), (800, 380), (560, 330), (760, 440)]),
                      ('zones', [(W - 1, 400), (W - 1, 60), (W - 1, H - 40), (W - 1, 400), (640, 420), (560, 70), (740, 60), (640, 420), (0, 400), (640, 420)])):
        at = grip(win(m)); mark = m.mark()
        m.move(*at); time.sleep(0.1); btn(m, True)
        for k in range(3):
            for p in way:
                glide(m, at, p, 24, 0.008); at = p
        glide(m, at, (640, 420)); time.sleep(0.3); btn(m, False)
        r = m.expect(r'frames=(\d+) shown=\d+\S* frame_us p50=(\d+) p90=(\d+) p99=(\d+)', 20, 'no drag log line', after=mark)
        got.append(tuple(map(int, r.groups())))
        time.sleep(1.0); m.key('esc'); time.sleep(0.4)
    (n0, a50, a90, a99), (n1, b50, b90, b99) = got
    t.note = 'frame us p50/p90/p99: open air %d/%d/%d (%d frames), zones %d/%d/%d (%d frames)' % (a50, a90, a99, n0, b50, b90, b99, n1)
    if b50 > a50 + 800:
        raise Bad('the zones cost too much: ' + t.note)


TESTS = {'snap_zones': zones, 'snap_offer': offer, 'snapperf': cost}
