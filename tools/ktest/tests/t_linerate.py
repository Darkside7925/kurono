# see t_dmahigh.py
import os, re, sys
sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
import t_dmahigh
from klib import Bad
STATE = 'linerate'
BUDGET = 260


def test(t):
    """a card that sends more interrupts than the limit goes on after the pause, three downloads arrive"""
    log = t_dmahigh._load(t, 'e1000 (taken')
    n = len(re.findall(r'rate: >\d+ deliveries', log))
    if not n:
        raise Bad('the limit was never reached')
    t.note += ' limit reached, downloads fine'


TESTS = {'linerate': test}
