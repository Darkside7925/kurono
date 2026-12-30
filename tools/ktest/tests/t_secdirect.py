# the gui asking directly while a lock is pending must not wait for the lock
import time
from klib import Bad

STATE = 'secdirect'
BUDGET = 70


def test(t):
    """a direct gui prompt goes up even with a lock pending, and can be answered"""
    m = t.m
    mark = m.mark()
    m.expect(r'\[gui\] firing interactive ksa prompt demo', 30, 'the prompt demo did not fire', after=mark)
    m.expect(r'\[ksa\] prompt look=normal', 4, 'the direct prompt waited for the pending lock', after=mark)
    time.sleep(0.5)
    m.key('esc', hold=0.05)
    m.expect(r'KSA-PROMPT-DEMO: prompt ran, verdict=DENY', 8, 'the direct prompt could not be answered', after=mark)
