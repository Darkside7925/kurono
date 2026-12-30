# kos swap of a kld driver, see swapdrv.py
import os, sys
sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
import swapdrv
STATE = 'swapnet'
BUDGET = 420
TESTS = {'swapdrv_net': swapdrv.net}
