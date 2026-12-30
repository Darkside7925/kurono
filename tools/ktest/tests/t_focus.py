import re
from klib import Bad, NotRun
STATE = 'desk'
BUDGET = 10


def alt_f4_hits_front(t):
    """a new window over a raised terminal gets the click and alt+f4, never the covered terminal"""
    m = t.m
    mark = m.mark()
    m.click(51, 85, 2)                                   # terminal
    m.expect(r'ring-3 terminal start', 5, 'no terminal', after=mark)
    m.wait(r'never', 1.0)
    m.click(51, 185, 2)                                  # files, over it
    m.wait(r'never', 1.0)
    m.key('alt', 'tab', hold=0.08)                       # the terminal in front again
    m.wait(r'never', 0.8)
    mark = m.mark()
    before = m.region(420, 60, 1100, 700)
    m.click(51, 485, 2)                                  # settings, over the terminal
    # on a slow pc it was not there yet after 1.5 s: the terminal was the window in front and rightly closed
    if not m.changed((420, 60, 1100, 700), before, 30, 0.2):
        raise NotRun('settings did not open')
    for _ in range(40):
        a = m.region(420, 60, 1100, 700)
        m.wait(r'never', 0.4)
        if m.region(420, 60, 1100, 700) == a:
            break
    m.click(700, 400)                                    # in settings, where the terminal lies under it
    m.wait(r'never', 0.5)
    shown = m.region(420, 60, 1100, 700)
    m.key('alt', 'f4', hold=0.08)
    if m.wait(r'\[exittty\] pid=\d+ code=129', 2.5, mark):
        raise Bad('alt+f4 closed the covered terminal, not the window in front')
    if not m.changed((420, 60, 1100, 700), shown, 1.0, 0.05):
        raise Bad('alt+f4 did not close the window in front')


TESTS = {'alt_f4_front': alt_f4_hits_front}
