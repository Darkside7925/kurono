# colour emoji and symbols on a page and in the tab title in firefox.
import os, shutil, time
from klib import Bad
STATE = 'ffemoji'
BUDGET = 60
PROOF = '$HOME/kw/semoji/proof'


def firefox(t):
    """emoji on a web page are coloured pictures"""
    m = t.m
    time.sleep(3)
    w, h, rgb = m.screen()
    os.makedirs(PROOF, exist_ok=True)
    shutil.copyfile(m.snap('firefox'), PROOF + '/firefox.png')
    c = 0
    for y in range(150, min(h - 80, 720)):
        for x in range(40, w - 40):
            r, g, b = rgb[(y * w + x) * 3:(y * w + x) * 3 + 3]
            if max(r, g, b) - min(r, g, b) > 90:
                c += 1
    if c < 3000:
        raise Bad('the page has few coloured pixels: %d' % c)
    m.note = 'firefox page: %d coloured pixels; look at firefox.png' % c


TESTS = {'emoji_firefox': firefox}
