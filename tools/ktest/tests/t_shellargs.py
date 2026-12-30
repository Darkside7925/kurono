# two kurono shell commands at once keep their own words
from klib import Bad
STATE = 'term'
BUDGET = 25


def test(t):
    """a kernel shell command keeps its arguments while another one is parsed"""
    m = t.m
    mark = m.mark()
    m.type('(kcmd ping -c 3 10.0.2.250 > /tmp/pa 2>&1; echo @@pa-end > /dev/kmsg) &\n')
    m.wait(r'never', 0.35)
    m.type('kcmd version ABCDEFGHIJKLMNOPQRSTUVWX\n')
    m.expect(r'\[kmsg\][^\n]*@@pa-end', 20, 'ping did not finish', after=mark)
    m.type('sed "s/^/@@pa /" /tmp/pa > /dev/kmsg; echo @@pa-out > /dev/kmsg\n')
    m.expect(r'\[kmsg\][^\n]*@@pa-out', 10, 'no ping output', after=mark)
    log = m.text()[mark:]
    end = log.find('@@pa-out')
    t.note = log[max(0, end - 220):end].replace('\n', ' ')
    if '--- 10.0.2.250 ping statistics ---' not in log[:end]:
        raise Bad('ping lost its host word: ' + t.note)
