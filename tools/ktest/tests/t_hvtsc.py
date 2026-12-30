import time
from klib import Bad
STATE = 'hvtsc'
BUDGET = 180


def hvtsc(t):
    """the firmware tsc_adjust skew is sanitised to zero, and tsc/tsc_adjust writes are refused, under the hypervisor"""
    m = t.cold()
    t.m = m
    m.expect(r'bsp tsc_adjust set to the laptop', 90, 'the skew test flag did not run')
    m.expect(r'firmware tsc_adjust 0x[0-9a-f]+[^\n]*forced to 0', 30, 'the skewed tsc_adjust was not forced to 0')
    if 'KEPT' in m.text():
        raise Bad('the skewed tsc_adjust was kept')
    m.expect(r'\[hypertest\] ok   writing the tsc faults', 30, 'writing the tsc was not refused under the hypervisor')
    m.expect(r'\[hypertest\] ok   moving tsc_adjust faults', 10, 'moving tsc_adjust was not refused under the hypervisor')
    m.expect(r'\[hypertest\] ok   zeroing tsc_adjust is fine', 10, 'zeroing tsc_adjust was refused')
    m.expect(r'\[hypertest\] PASS', 30, 'the hypervisor self test failed')
    m.expect(r'ring-3 terminal start', 60, 'the shell did not start with the skewed clock')
TESTS = {'hvtsc': hvtsc}
