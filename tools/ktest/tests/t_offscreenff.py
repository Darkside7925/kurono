# Firefox hangs off the screen: client pictures at negative x and past the edges
import os, sys, time
sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
from klib import Bad
from t_offscreen import wins, one, drag, shot
STATE = 'ff'
BUDGET = 120


def offscreen_ff(t):
    """Firefox goes off each side, pictures and all"""
    m = t.m
    # the terminal behind Firefox is the one it runs in: a second one from the dock
    mark = m.mark(); m.click(472, 760)
    m.expect(r'ring-3 terminal start', 15, 'no terminal from the dock', after=mark); time.sleep(3)
    mark = m.mark()
    m.type('k(){ "$@" 2>&1|sed s/^/@@/ >/dev/kmsg; echo @@end >/dev/kmsg; }\nk echo ready; clear\n')
    m.expect(r'@@ready', 15, 'the shell did not answer', after=mark)
    print('   windows:', [w['line'] for w in wins(m).values()], flush=True)
    shot(m, 'ff_start')
    # keep the terminal reachable for typing: alt+tab between the two
    def ask():
        m.key('alt', 'tab', hold=0.08); time.sleep(0.6)
        r = wins(m)
        m.key('alt', 'tab', hold=0.08); time.sleep(0.6)
        return next(w for w in r.values() if 'firefox' in w['line'].lower())
    m.key('alt', 'tab', hold=0.08); time.sleep(0.8)
    w = ask()
    print('   ff', w['line'], flush=True)
    drag(m, 400, w['y'] + 12, 700, w['y'] + 90)   # pulled out of maximized
    w = ask()
    print('   ff unpinned', w['line'], flush=True)
    gx = min(w['x'] + 700, 1200)
    drag(m, gx, w['y'] + 12, 120, w['y'] + 60)
    n = ask()
    print('   ff left', n['line'], flush=True)
    shot(m, 'ff_left')
    if n['x'] >= 0:
        raise Bad('firefox did not go past the left edge: %s' % n['line'])
    gx = max(n['x'] + n['w'] - 250, 40)
    drag(m, gx, n['y'] + 12, 1250, n['y'] + 180)
    r = ask()
    print('   ff right', r['line'], flush=True)
    shot(m, 'ff_right')
    if r['x'] + r['w'] <= 1280 or r['y'] + r['h'] <= 800:
        raise Bad('firefox did not go past the right and bottom edge: %s' % r['line'])
    # a menu opened by the edge stays on the screen
    m.move(1262, 640); time.sleep(0.2)
    for down in (True, False):
        m.cmd('input-send-event', {'events': [{'type': 'btn', 'data': {'button': 'right', 'down': down}}]})
        time.sleep(0.08)
    time.sleep(1.5)
    shot(m, 'ff_menu')
    m.key('esc'); time.sleep(0.5)
    gx = r['x'] + 90
    drag(m, gx, r['y'] + 12, 130, 60)
    b = ask()
    print('   ff back', b['line'], flush=True)
    shot(m, 'ff_back')
    if b['x'] < -40 or b['x'] > 100:
        raise Bad('firefox did not come back: %s' % b['line'])
    if m.panics():
        raise Bad('fault: %s' % m.panics())
    t.note = 'firefox out left, right and bottom and back'


TESTS = {'offscreen_ff': offscreen_ff}
