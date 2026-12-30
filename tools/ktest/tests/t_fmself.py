# Files (ring-3 build): a folder moved onto itself, into itself or below itself stays whole.
import time
import fmtest
from klib import Bad
from t_offscreen import wins
STATE = 'term'
BUDGET = 120
W = '/home/user/fmself'


def btn(m, down):
    m.cmd('input-send-event', {'events': [{'type': 'btn', 'data': {'button': 'left', 'down': down}}]})
    time.sleep(0.06)


def drag(m, x0, y0, x1, y1):
    m.move(x0, y0); time.sleep(0.15)
    btn(m, True)
    for i in range(1, 9):
        m.move(x0 + (x1 - x0) * i // 8, y0 + (y1 - y0) * i // 8); time.sleep(0.05)
    btn(m, False)
    time.sleep(2.0)


def whole(m, box):
    out = fmtest.sh(m, 'test "$(cat %s/%s/a.txt %s/%s/sub/b.txt)" = aaabbb && echo whole || echo lost; ls -lR %s' % (W, box, W, box, W))
    return '@@whole' in out, out[-500:]


def test(t):
    """Files: a folder dropped on its own row or cut and pasted into itself keeps every file"""
    m = t.m
    out = fmtest.sh(m, 'rm -rf %s; for b in drop paste under; do mkdir -p %s/$b/sub; printf aaa > %s/$b/a.txt; '
                       'printf bbb > %s/$b/sub/b.txt; done; echo made' % (W, W, W, W))
    if '@@made' not in out:
        raise Bad('setup: ' + out[-300:])
    m.click(51, 185, 2); time.sleep(1.5)
    m.key('alt', 'tab', hold=0.08); time.sleep(0.8)      # the list is asked for in the terminal
    w = next((v for v in wins(m).values() if 'file' in v['line'].lower()), None)
    m.key('alt', 'tab', hold=0.08); time.sleep(0.8)
    if not w:
        raise Bad('no Files window')
    print('   files', w['line'], flush=True)
    bad = []

    def back(box, what):
        m.key('alt', 'tab', hold=0.08); time.sleep(0.8)
        ok, seen = whole(m, box)
        print('   %s: %s' % (what, 'whole' if ok else 'LOST'), flush=True)
        if not ok:
            bad.append(what + ': ' + seen)
        m.key('alt', 'tab', hold=0.08); time.sleep(0.8)

    fmtest.go(m, W)
    t.shot('list') if hasattr(t, 'shot') else None
    # rows: drop, paste, under. client top + tabs 26 + tools 32 + 2 + path 24, rows of 22
    for top in (32, 28, 36):
        y = w['y'] + top + 26 + 32 + 2 + 24 + 11
        drag(m, w['x'] + 200, y, w['x'] + 216, y)
    back('drop', 'dropped on its own row')
    for box, n, where in (('paste', 2, 'paste'), ('under', 3, 'under/sub')):
        fmtest.go(m, W)
        for _ in range(n):
            m.key('down', hold=0.05); time.sleep(0.2)
        m.key('ctrl', 'x', hold=0.2); time.sleep(0.3)
        fmtest.go(m, W + '/' + where)
        m.key('ctrl', 'v', hold=0.2); time.sleep(2.0)
        back(box, 'cut and pasted into ' + where)
    if bad:
        raise Bad(' | '.join(bad))
    t.note = 'three ways onto itself, every file still there'
