# the kernel swap's Stop button, with the real five seconds, see t_hot.py
import os, sys
sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
import t_hot
STATE = 'hotwait'
BUDGET = 30
TESTS = {'hot_stop': t_hot.stop}
