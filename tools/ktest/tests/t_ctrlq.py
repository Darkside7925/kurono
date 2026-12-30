import time
from klib import Bad
STATE = 'ff'
BUDGET = 30


def test(t):
    """Ctrl+Q closes Firefox (no warning dialog left waiting); Alt+F4 did"""
    m = t.m
    time.sleep(1.0)
    mark = m.mark()
    m.key('ctrl', 'q', hold=0.05)
    try:
        m.expect(r'\[wldrop\]', 8, 'Firefox did not close after Ctrl+Q', after=mark)
    except Bad:
        tail = [l for l in m.text()[mark:].split('\n') if 'title' in l or 'wldrop' in l][-3:]
        raise Bad('Ctrl+Q left Firefox open: ' + ' | '.join(x[-120:] for x in tail))
