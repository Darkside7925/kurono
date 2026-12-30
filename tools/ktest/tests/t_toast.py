# a toast on screen while a window is dragged, switched, minimised and maximised
import re, time
from klib import Bad
STATE = 'term'
BUDGET = 30


def alive(m, what):
    mark = m.mark()
    m.key('print', hold=0.08)
    if not m.wait(r'\[screenshot\] (saved|FAILED)', 5, mark):
        raise Bad('the desktop stopped drawing after ' + what)


def toast(t, n):
    mark = t.m.mark()
    t.m.key('print', hold=0.08)
    t.m.expect(r'\[screenshot\] saved', 8, 'print screen did not post a toast', after=mark)


def geom(m):
    mark = m.mark()
    m.type('k kos win list\n')
    m.expect(r'@@end', 10, 'kos win list did not finish', after=mark)
    rows = []
    for g in re.finditer(r'@@(\d+)\s+\w+\s+\w*\s+(-?\d+),(-?\d+)\s+(\d+)x(\d+)', m.text()[mark:]):
        rows.append(g.groups())
    if not rows:
        raise Bad('kos win list gave no window')
    bid = max(rows, key=lambda r: int(r[3]) * int(r[4]))
    return {'id': int(bid[0]), 'x': int(bid[1]), 'y': int(bid[2]), 'w': int(bid[3]), 'h': int(bid[4])}


def drag(m, x0, y0, x1, y1):
    def btn(down):
        m.cmd('input-send-event', {'events': [{'type': 'btn', 'data': {'button': 'left', 'down': down}}]})
        time.sleep(0.05)
    m.move(x0, y0); time.sleep(0.08)
    btn(True)
    for i in range(1, 7):
        m.move(x0 + (x1 - x0) * i // 6, y0 + (y1 - y0) * i // 6); time.sleep(0.04)
    btn(False)
    time.sleep(0.25)


def test(t):
    m = t.m
    w0 = geom(m)
    tx, ty = w0['x'] + w0['w'] // 2, w0['y'] + 12
    toast(t, 1)
    drag(m, tx, ty, tx + 90, ty + 60)
    alive(m, 'drag')
    w1 = geom(m)
    if w1['x'] == w0['x'] and w1['y'] == w0['y']:
        raise Bad('the window did not move')
    toast(t, 2)
    m.key('meta_l', 'ctrl', 'right', hold=0.1); time.sleep(0.4)
    alive(m, 'workspace right')
    m.key('meta_l', 'ctrl', 'left', hold=0.1); time.sleep(0.4)
    alive(m, 'workspace back')
    toast(t, 3)
    m.key('meta_l', 'd', hold=0.1); time.sleep(0.5)
    alive(m, 'minimise')
    m.key('meta_l', 'd', hold=0.1); time.sleep(0.5)
    alive(m, 'restore')
    toast(t, 4)
    m.key('meta_l', 'up', hold=0.1); time.sleep(0.6)
    alive(m, 'maximise')
    m.key('meta_l', 'down', hold=0.1); time.sleep(0.5)
    alive(m, 'restore maximised')
    m.note = 'toast during drag, switch, minimise and maximise ok'
TESTS = {'toast_actions': test}
