# the kernel swap asks the person at the machine first, see t_hot.py
import os, sys
sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
import t_hot
STATE = 'term'
BUDGET = 30
TESTS = {'hot_ask': t_hot.ask}
