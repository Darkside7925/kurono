# a driver container that starts late, after the touchpad's and the network card's
from klib import selftest


def test(t):
    """a first load that fails tells whoever waits for it"""
    selftest(t, 'latetest')


STATE, BUDGET = 'latefail', 90
