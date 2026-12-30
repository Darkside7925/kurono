# the kernel swap with the home on an ext4 partition, see t_hot.py
import os, sys
sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
import t_hot
STATE = 'hotext4'
BUDGET = {'hot4_bad': 150, 'hot4_power': 90, 'hot4_commit': 90, 'hot4_one': 60}
TESTS = {'hot4_bad': t_hot.ext4_bad, 'hot4_power': t_hot.power, 'hot4_commit': t_hot.commit, 'hot4_one': t_hot.one}
