import re, time
from klib import Bad
STATE = 'noask'
BUDGET = 25


def test(t):
    """kos app launch comes back at once, and after many of them kos still answers"""
    m = t.m
    for i, a in enumerate(('mediaplayer', 'calculator', 'filemanager', 'mediaplayer', 'texteditor', 'clock', 'mediaplayer', 'calculator')):
        mark = m.mark()
        m.type('kos app launch %s >/dev/null 2>&1; echo launched%d > /dev/kmsg\n' % (a, i), 0.006)
        # the window that opens takes the keyboard: each line is typed whole before it runs
        m.expect(r'\[kmsg\][^\n]*launched%d\b' % i, 10, 'kos app launch %s did not come back (number %d)' % (a, i + 1), after=mark)
        m.type('', 0)
        time.sleep(0.8)
        m.click(330, 600)
        time.sleep(0.3)
