# the emoji picker into a page in firefox.
import os, re, shutil, time
from klib import Bad
STATE = 'ffclip'
BUDGET = 90
PROOF = '$HOME/kw/semoji/proof'


def page_sum(s):
    h = 0
    for c in s:
        h = (h * 31 + ord(c)) & 0xFFFFFFFF
    return h


def picker_ff(t):
    """super+. over a textarea, search, enter: the page gets the emoji"""
    m = t.m
    m.click(600, 230)
    time.sleep(0.5)
    m.key('ctrl', 'a')
    m.key('delete')
    m.type('abc')
    m.key('ctrl', 'a')
    m.key('ctrl', 'c')
    time.sleep(0.6)
    m.key('delete')
    m.type('q')
    m.key('backspace')
    time.sleep(0.6)
    m.move(600, 230)
    mark = m.mark()
    m.key('meta_l', 'dot', hold=0.08)
    time.sleep(1.0)
    m.type('rocket', gap=0.03)
    time.sleep(0.8)
    os.makedirs(PROOF, exist_ok=True)
    shutil.copyfile(m.snap('pick_ff'), PROOF + '/pick_ff.png')
    m.key('ret')
    s = '\U0001F680'
    m.expect(r'kclip:1:%d:' % page_sum(s), 10, 'the page did not get the emoji: %r' %
             re.findall(r'title [^\n]*kclip[^\n]*', m.text())[-3:], after=mark)
    time.sleep(0.8)
    shutil.copyfile(m.snap('pick_ff_after'), PROOF + '/pick_ff_after.png')
    time.sleep(1.5)
    mark = m.mark()
    m.key('ctrl', 'v')
    m.expect(r'kclip:4:%d:' % page_sum(s + 'abc'), 10, 'the clipboard was not kept: %r' %
             re.findall(r'title [^\n]*kclip[^\n]*', m.text())[-3:], after=mark)
    m.note = 'the page got the rocket, the clipboard was kept'


TESTS = {'emoji_pick_ff': picker_ff}
