import time
from klib import Bad

STATE = 'term'
BUDGET = 70


def clipraw(t):
    """60000 bytes put on the clipboard by osc 52, pasted into head -c: every byte, raw mode (no pty drop)"""
    m = t.m
    mark = m.mark()
    m.type("(tr -dc a-zA-Z0-9 </dev/urandom 2>/dev/null|head -c 60000 >/tmp/c1); (printf '\\033]52;c;'; base64 -w0 /tmp/c1; printf '\\007') >/tmp/c1.osc; echo H1 > /dev/kmsg\n", 0.004)
    m.expect(r'\[kmsg\][^\n]*H1\b', 20, 'the clipboard text was not made', after=mark)
    mark = m.mark()
    m.type("printf '\\033[?2004l'; cat /tmp/c1.osc; stty -icanon -echo; echo G1 > /dev/kmsg; head -c 60000 > /tmp/c2; stty sane; echo D1 > /dev/kmsg\n", 0.004)
    m.expect(r'\[kmsg\][^\n]*G1\b', 20, 'the terminal did not reach the reader', after=mark)
    time.sleep(1.2)
    mark = m.mark()
    m.key('ctrl', 'shift', 'v')
    m.expect(r'\[kmsg\][^\n]*D1\b', 30, 'the paste did not deliver 60000 bytes', after=mark)
    mark = m.mark()
    m.type('k sh -c "cmp /tmp/c1 /tmp/c2; echo CMP=$?"\n')
    m.expect(r'@@CMP=0\b', 10, 'the pasted bytes differ from the copied ones', after=mark)


TESTS = {'clipraw': clipraw}
