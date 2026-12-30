# kos swap changes the system: from a terminal it waits for the operator's approval
import time
from klib import Bad

STATE = 'term'
BUDGET = 30


def test(t):
    """without an approval nothing is swapped"""
    m = t.m
    mark = m.mark()
    m.type('kos swap app calculator /system/apps/calculator\n', 0.008)
    m.expect(r'\[admin\] prompt: ', 8, 'no approval was asked', after=mark)
    time.sleep(2.0)
    if '[swap]' in m.text()[mark:] or 'ring-3 calculator start' in m.text()[mark:]:
        raise Bad('the swap ran before anybody approved it')
    m.key('esc')
    time.sleep(2.0)
    if '[swap]' in m.text()[mark:] or 'ring-3 calculator start' in m.text()[mark:]:
        raise Bad('the swap ran although it was refused')
