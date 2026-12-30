# kos swap of a kld driver, see swapdrv.py
import os, sys
sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
import swapdrv
STATE = 'swapwifi'
BUDGET = 220
TESTS = {'swapdrv_wifi': swapdrv.wifi}
