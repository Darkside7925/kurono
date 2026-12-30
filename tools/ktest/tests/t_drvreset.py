# a forced restart resets the card. real cards come back with empty address registers (bars):
# resetwipe does the same here, and the network has to work afterwards all the same.
import re, time, os, sys
sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
from klib import Bad, NotRun
from states import PORT
from t_swap import put
from drvhelp import run

STATE, BUDGET = 'drvreset', 150


def fetch(m, when):
    out = run(m, '{ rm -f /tmp/n.txt; wget -q -O /tmp/n.txt http://10.0.2.100:%d/swap/drv.txt; cat /tmp/n.txt; }' % PORT, 40)
    if 'still-here' not in out:
        raise Bad('no network %s: %s' % (when, out[:200]))


def test(t):
    """a card whose address registers are lost in the reset carries the network again, three times in a row"""
    m = t.m
    put('drv.txt', b'still-here\n')
    end = time.time() + 40
    while 'running' not in run(m, 'kos driver list | grep -E " e1000e? "'):
        if time.time() > end:
            raise NotRun('no wired container: ' + run(m, 'kos driver list')[:300])
        time.sleep(2)
    fetch(m, 'before')
    for i in range(3):
        mark = m.mark()
        out = run(m, 'kos driver restart e1000e --force --wait 25', 45)
        if 'restarted' not in out:
            raise Bad('restart %d: %s' % (i + 1, out[:300]))
        log = m.text()[mark:]
        if 'resetwipe: bars and command register emptied' not in log:
            raise Bad('the card was not really reset: ' + ' '.join(re.findall(r'reset device: [^\r\n]*', log)))
        time.sleep(3)
        fetch(m, 'after restart %d' % (i + 1))
    how = re.findall(r'reset device: ([^\r\n]*)', m.text())
    t.note += ' 3 resets, last: %s' % (how[-1] if how else '?')
