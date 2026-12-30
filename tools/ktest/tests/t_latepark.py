# a parked driver container that is stopped for good reports it
from klib import Bad, selftest


def test(t):
    """a clean exit parked is stopped for good and says so"""
    selftest(t, 'latetest')
    if '[kld-sup] hwsim stopped for good' not in t.m.text():
        raise Bad('parked and stopped driver never said stopped for good')


STATE, BUDGET = 'latepark', 90
