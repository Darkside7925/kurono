# clipboard history and firefox: a password field is never recorded.
import os, re, shutil, time
from klib import Bad
from states import PORT
STATE = 'ffclip'
BUDGET = 120


def counts(m):
    mark = m.mark()
    m.key('meta_l', 'v', hold=0.08)
    got = m.expect(r'\[cliphist\] open n=(\d+) bytes=(\d+)', 30, 'super+v opened nothing', after=mark)
    time.sleep(1.0)
    os.makedirs('$HOME/kw/semoji/proof', exist_ok=True)
    shutil.copyfile(m.snap('pw'), '$HOME/kw/semoji/proof/hist_firefox.png')
    m.key('esc')
    time.sleep(1.0)
    return int(got.group(1)), int(got.group(2))


def password(t):
    """copying in a page is listed; a password field gives nothing to copy"""
    m = t.m
    m.click(600, 230)
    time.sleep(0.5)
    m.key('ctrl', 'a')
    m.type('from-the-page')
    m.key('ctrl', 'a')
    m.key('ctrl', 'c')
    time.sleep(1.5)
    before = counts(m)
    if before[0] < 1:
        raise Bad('the copy in the page is not listed')
    # the page sees ctrl+l first and firefox moves the focus when it answers: on a slow pc after more than half a
    # second, and the start of the address was typed into the page (it opened 0.0.2.100)
    mark = m.mark()
    m.key('ctrl', 'l')
    m.expect(r'title [^\n]*kclip blur', 30, 'ctrl+l did not leave the page', after=mark)
    time.sleep(0.3)
    mark = m.mark()
    m.type('http://10.0.2.100:%d/pw.html\n' % PORT, gap=0.03)
    m.expect(r'title [^\n]*kpw ready', 60, 'the password page did not open', after=mark)
    time.sleep(1.5)
    mark = m.mark()
    m.type('hunter2', gap=0.05)
    m.expect(r'title [^\n]*kpw:7', 30, 'the password field did not get the keys', after=mark)
    m.key('ctrl', 'a')
    m.key('ctrl', 'c')
    time.sleep(2)
    after = counts(m)
    if after != before:
        raise Bad('the history changed after copying in a password field: %s -> %s' % (before, after))
    m.note = 'page copy listed (%d entries); password copy not recorded' % before[0]


TESTS = {'hist_password': password}
