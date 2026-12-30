import re, time
from klib import Bad
from states import PORT
STATE = 'swapnet'       # the card behind a driver container, as wi-fi is
BUDGET = 260


def _count(m):
    k = m.mark()
    m.type('kcmd ss > /tmp/ss 2>/dev/null; grep "in use" /tmp/ss > /tmp/c; k cat /tmp/c\n')
    return int(m.expect(r'@@sockets in use: (\d+)', 20, 'ss', after=k).group(1))


def test(t):
    """connections closed while the cable is out do not stay for ever"""
    m = t.m
    base = _count(m)
    m.type('for i in 1 2 3 4 5 6 7 8 9 10 11 12; do (sleep 900 | nc 10.0.2.100 %d >/dev/null 2>&1) & done; sleep 4; k echo open\n' % PORT)
    m.expect(r'@@open', 30, 'twelve connections')
    up = _count(m)
    if up < base + 8:
        raise Bad('only %d connections' % (up - base))
    m.cmd('set_link', {'name': 'n0', 'up': False})
    time.sleep(3)
    k = m.mark()
    m.type('killall nc; sleep 1; k echo shut\n')
    m.expect(r'@@shut', 30, 'closed', after=k)
    time.sleep(3)
    m.cmd('set_link', {'name': 'n0', 'up': True})
    end = time.time() + 120
    while time.time() < end:
        n = _count(m)
        if n <= base:
            t.note += ' all gone %d s after the cable was back' % (time.time() - end + 120)
            return
        time.sleep(5)
    raise Bad('%d closed connections are still there two minutes after the cable was back' % (n - base))
