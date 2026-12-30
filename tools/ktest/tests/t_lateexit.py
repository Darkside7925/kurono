# a driver container that starts late, after the touchpad's and the network card's
from klib import selftest


def test(t):
    """a clean exit of a late driver tells whoever waits for it"""
    selftest(t, 'latetest')


STATE, BUDGET = 'lateexit', 90
