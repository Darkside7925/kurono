# snapping without its animation (kurono.wm.snapanim=0): the edges work, there is no strip
import os, sys, time
sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
from klib import Bad
from t_snap import W, drag, cell, want, win
STATE = 'term_nosnap'
BUDGET = 40


def off(t):
    m = t.m
    top = drag(m, (W // 2, 0))
    want('top edge', top, 0, W)
    want('left edge', drag(m, (W // 2, 300), (0, 400)), 0, W // 2, top['y'], top['h'])
    g = drag(m, (W // 2, 300))
    n = drag(m, (W // 2, top['y'] + 20), cell(0, 6, 12, top=top['y']))
    if n['w'] != g['w']:
        raise Bad('a strip that must not exist snapped: %s' % n)
    for _ in range(2):
        m.key('meta_l', 'left', hold=0.02); time.sleep(0.5)
        want('super+left', win(m), 0, W // 2)
    t.note = 'edges as before, no strip, super+left stays the half'


TESTS = {'snap_zones_off': off}
