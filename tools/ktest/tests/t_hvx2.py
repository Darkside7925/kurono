import time
from klib import Bad
STATE = 'hvx2'
BUDGET = 150


def hvx2(t):
    """leaving firmware x2apic under the hypervisor on a fresh boot: the apic disable sequence is allowed"""
    m = t.cold()
    t.m = m
    m.expect(r'\[SMP\] x2apictest: forced x2apic on', 90, 'the test did not force x2apic on')
    m.expect(r'\[SMP\] x2apic disabled, back in xapic mode', 30, 'x2apic was not switched back to xapic at boot')
    m.expect(r'ring-3 terminal start', 60, 'the shell did not start after the x2apic switch')
TESTS = {'hvx2': hvx2}
