# a swap with no memory left below 4 gb, and the log of its own that a swapped in kernel gets
import os, sys, time
sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
from klib import Bad
from t_hot import Hot, KEPT


def test(t):
    """a kernel swap works although programs hold all memory below 4 GB, and the new kernel logs to KTRIAL.LOG"""
    h = Hot(t)
    mark, t0 = h.go()
    t.m.expect(KEPT, 45, 'the new kernel did not prove itself', after=mark)
    text = t.m.text()[mark:]
    if 'this kernel is on trial, logging to KTRIAL.LOG' not in text:
        raise Bad('the new kernel writes over the log of the old one')
    t.m.expect(r'\[swap\] the session is back', 30, 'the windows did not come back', after=mark)
    time.sleep(1.5)
    h.shell()
    # its text holds this shell's own markers: only counted here
    n = h.sh('kos kernel log >/dev/null; grep -c "this kernel is on trial" /home/user/.kurono/ktrial.log', 30).strip()
    if n != '1':
        raise Bad('kos kernel log does not have the trial: ' + n[:200])


STATE, BUDGET = 'hotlow', 80
