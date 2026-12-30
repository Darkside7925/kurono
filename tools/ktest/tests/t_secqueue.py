# two approval requests while the screen is locked both wait and come one after the other
import time
from klib import Bad
import t_seclock

STATE = 'secwait'
BUDGET = 60


def test(t):
    """two requests queue behind the lock and are shown one after the other on unlock"""
    m = t.m
    t_seclock.helper(t)
    mark = m.mark()
    m.type("(sleep 1; /tmp/secsend 'kos kill 111111') & (sleep 1; /tmp/secsend 'kos kill 222222') &\n", 0.006)
    time.sleep(0.5)
    m.key('meta_l', 'l')
    m.expect(r'\[lock\] lock screen up', 6, 'the screen did not lock', after=mark)
    time.sleep(3.0)
    txt = m.text()[mark:]
    if '[ksa] prompt look=' in txt:
        raise Bad('a prompt was shown over the lock screen')
    if 'timed out' in txt or '[admin] denied' in txt or 'already active' in txt:
        raise Bad('a request was denied or timed out while the screen was locked')
    m.click(640, 400)
    time.sleep(1.2)
    m.type('user\n', 0.03)
    m.expect(r'\[lock\] signed in', 10, 'the lock screen did not unlock', after=mark)
    r1 = m.expect(r'\[ksa\] prompt look=normal program=[^\r\n]*? detail=([^\r\n]*)\r?\n', 10,
                  'the first queued prompt did not come up', after=mark)
    first = r1.group(1)
    if '111111' not in first and '222222' not in first:
        raise Bad('not a queued request: ' + first)
    time.sleep(0.8)
    if 'prompt timed out' in m.text()[mark:]:
        raise Bad('the first prompt timed out')
    dmark = m.mark()
    m.key('esc', hold=0.05)
    m.expect(r'\[admin\] denied: ', 8, 'the first prompt was not denied', after=mark)
    r2 = m.expect(r'\[ksa\] prompt look=normal program=[^\r\n]*? detail=([^\r\n]*)\r?\n', 10,
                  'the second queued prompt did not come up after the first', after=dmark)
    second = r2.group(1)
    if ('111111' in first and '222222' not in second) or ('222222' in first and '111111' not in second):
        raise Bad('the two prompts were not different requests: ' + first + ' | ' + second)
    m.key('esc', hold=0.05)
    m.expect(r'\[admin\] denied: ', 8, 'the second prompt was not denied', after=dmark)
