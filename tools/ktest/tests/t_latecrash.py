# a driver container that starts late, after the touchpad's and the network card's
from klib import selftest

FAULTS_EXPECTED = True   # the container crashes on purpose


def test(t):
    """after three crashes whoever waits for it is told"""
    selftest(t, 'latetest')


STATE, BUDGET = 'latecrash', 100
