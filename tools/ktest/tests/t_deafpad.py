# one lost interrupt must not kill the touchpad until its driver is started anew
import os, sys
sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
from klib import NotRun
from swapdrv import moved


def test(t):
    """a touchpad whose interrupt got lost goes on after two seconds"""
    m = t.m
    if not m.wait(r'the next interrupt gets lost', 30):
        raise NotRun('the simulated touchpad lost nothing')
    m.wait(r'never', 6)
    moved(t, None, 'after one lost interrupt')
    m.expect(r'a report waited with no interrupt after \d+, read by hand', 2, 'nobody noticed')


STATE, BUDGET = 'deafpad', 60
