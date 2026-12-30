# kos swap of a kld driver, see swapdrv.py
import os, sys
sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
import swapdrv
from klib import term_cold
STATE = 'swaptouch'
ALONE = True      # beside many machines the touchpad moved nothing, three runs of three
BUDGET = 220

def _touch(t):
    term_cold(t)
    swapdrv.touch(t)


TESTS = {'swapdrv_touch': _touch}
