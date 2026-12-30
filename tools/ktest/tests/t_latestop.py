# a driver container that starts late, after the touchpad's and the network card's
from klib import selftest


def test(t):
    """it starts at all, and can be stopped for good"""
    selftest(t, 'latetest')


STATE, BUDGET = 'latestop', 100
