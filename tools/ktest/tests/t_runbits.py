# the net under the scheduler's marks reports a lost one, not one that is only late
import time
from klib import NotRun


def test(t):
    """marks that come 1 ms late are not reported as lost (the runner fails a test for that line)"""
    m = t.m
    m.type('for i in 1 2 3 4; do (while :; do /bin/true; done) & done >/dev/null 2>&1\n')
    if not m.wait(r'\[runbits\] a mark came late', 60):
        raise NotRun('no mark was seen late in a minute')
    m.wait(r'never', 10)
    m.type('kill %1 %2 %3 %4\n')


STATE, BUDGET = 'runslow', 120
