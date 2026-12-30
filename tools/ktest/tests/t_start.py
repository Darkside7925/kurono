import re
import klib
from klib import Bad
STATE = 'desk'


def test(t):
    """the start had no fault, the desktop answers, a double click opens the terminal"""
    boot = open(t.state + '/boot.log', 'rb').read().decode('utf-8', 'replace')
    bad = [l for l in boot.split('\n') if re.search(klib.PANIC, l)]
    if bad:
        raise Bad('the start logged: ' + bad[0][:150])
    t.m.open_terminal(t)
