# a restart of the pc and the touchpad's driver
import re
from klib import Bad


def test(t):
    """on a restart that takes a while the driver puts the pad to sleep and is not started again before the reset"""
    m = t.m
    mark = m.mark()
    m.type('reboot\n')
    m.expect(r'\[power\] resetting the machine', 40, 'no restart', after=mark)
    out = m.text()[mark:].split('resetting the machine')[0]
    if re.search(r'spawned pid=\d+ i2chid', out):
        raise Bad('the driver was started again on the way down')
    if 'the pad sleeps, the driver ends' not in out:
        raise Bad('the driver was cut off in the middle instead of ended')


STATE, BUDGET = 'paddown', 90
