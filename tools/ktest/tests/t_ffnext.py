import re
from klib import Bad
STATE = 'ffn'
BUDGET = 40


def test(t):
    """the second firefox package installs, runs with its own profile and paints a moving page"""
    m = t.m
    v = re.search(r'\[fftl\] firefox (\d+) profile (\S+)', open(t.state + '/boot.log', errors='replace').read())   # said before the freeze
    if not v:
        raise Bad('no version line')
    t.note = 'firefox %s, profile %s' % v.groups()
    if int(v.group(1)) <= 140 or v.group(2) == 'kurono.default':
        raise Bad('not the next firefox or the old profile: ' + t.note)
    a = m.region(0, 100, 640, 500)
    m.wait(r'never', 1.5)
    if a == m.region(0, 100, 640, 500):
        raise Bad('the page does not move: ' + t.note)
