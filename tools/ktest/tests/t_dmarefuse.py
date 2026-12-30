# see t_dmahigh.py
import os, sys
sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
import t_dmahigh
STATE = 'dmarefuse'
BUDGET = 150
TESTS = {'dmarefuse': t_dmahigh.refused}
