# a driver's interrupt line that came too often is masked for the rest of 100 ms, and must come back
import os, sys, time
sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
from klib import Bad, NotRun
from t_swap import G, put
from swapdrv import fetch


def test(t):
    """a network card whose interrupts go over the budget all the time keeps working"""
    g = G(t)
    put('small.txt', b'here\n')
    if 'line irq' not in open(t.state + '/boot.log', errors='replace').read():
        raise NotRun('the card does not use an interrupt line here')
    for i in range(4):
        fetch(g, 'small.txt')
        time.sleep(1)
    n = t.m.text().count('masked to the next window')
    if not n:
        raise NotRun('the budget was never reached')
    t.note = 'masked %d times' % n


STATE, BUDGET = 'linebudget', 120
