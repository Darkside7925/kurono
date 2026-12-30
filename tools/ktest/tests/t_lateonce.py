# a driver container that starts late, after the touchpad's and the network card's
from klib import selftest

FAULTS_EXPECTED = True   # the container crashes on purpose


def test(t):
    """a driver that may run once per start (nouveau) is not started again after a crash"""
    selftest(t, 'latetest')


STATE, BUDGET = 'lateonce', 100
