# the emoji picker (super+.): search, keys, mouse, recently used, into the terminal.
import os, shutil, time
from klib import Bad
STATE = 'term'
BUDGET = 90
PROOF = '$HOME/kw/semoji/proof'


def proof(t, name):
    os.makedirs(PROOF, exist_ok=True)
    shutil.copyfile(t.m.snap(name), '%s/%s.png' % (PROOF, name))


def open_picker(m):
    before = m.screen()[2]
    m.key('meta_l', 'dot', hold=0.08)
    time.sleep(1.0)
    if m.screen()[2] == before:
        raise Bad('super+. opened nothing')


def pick(t, keys=(), query='', name=None):
    m = t.m
    open_picker(m)
    if query:
        m.type(query, gap=0.03)
        time.sleep(0.6)
    for k in keys:
        m.key(k)
        time.sleep(0.15)
    time.sleep(0.4)
    if name:
        proof(t, name)
    m.key('ret')
    time.sleep(1.0)


def run_echo(t):
    m = t.m
    mark = m.mark()
    m.type('\n')
    m.expect(r'pid=\d+: @@end', 8, 'the shell did not answer', after=mark)
    import re
    got = re.search(r'pid=\d+: @@(?!end)(.*)', m.text()[mark:])
    return got.group(1).strip() if got else ''


def picker(t):
    """search by name and keyword, arrows, enter, esc, recents, mouse; the choice lands in the terminal"""
    m = t.m
    # something on the clipboard: the picker must leave it there
    m.type("printf '\\033]52;c;a2VlcG1l\\a'\n", gap=0.004)      # keepme
    time.sleep(1.5)
    m.type('clear; k echo ')
    pick(t, query='rocket', name='pick_search')
    pick(t, query='lol', name='pick_keyword')       # a cldr keyword, not in any name
    got = run_echo(t)
    if not got.startswith('\U0001F680') or len(got) < 2:
        raise Bad('terminal got %r' % got)
    lol = got[1:]
    # recents: the last one first
    m.type('clear; k echo ')
    open_picker(m)
    proof(t, 'pick_recent')
    m.key('ret')
    time.sleep(1.0)
    got = run_echo(t)
    if got != lol:
        raise Bad('the first recent is %r, expected %r' % (got, lol))
    # arrows: one to the right is the one picked before it
    m.type('clear; k echo ')
    pick(t, keys=('right',))
    got = run_echo(t)
    if got != '\U0001F680':
        raise Bad('right arrow picked %r' % got)
    # esc leaves the line alone
    m.type('clear; k echo x')
    open_picker(m)
    m.key('esc')
    time.sleep(0.8)
    got = run_echo(t)
    if got != 'x':
        raise Bad('after esc the line was %r' % got)
    # mouse: the panel opens under the pointer (344 wide, 18 below it); click the second recent one
    m.type('clear; k echo ')
    m.move(640, 200)
    time.sleep(0.3)
    open_picker(m)
    cell = (640 - 172 + 12 + 40 + 20, 200 + 18 + 54 + 20 + 20)
    m.move(*cell)
    time.sleep(0.4)
    proof(t, 'pick_hover')
    m.click(*cell)
    time.sleep(1.0)
    got = run_echo(t)
    if not got or got == '\U0001F680':
        raise Bad('a click on the second recent one gave %r' % got)
    time.sleep(1.0)
    m.type('clear; k echo ')
    m.key('ctrl', 'shift', 'v')
    time.sleep(0.8)
    got = run_echo(t)
    if got != 'keepme':
        raise Bad('the clipboard now holds %r' % got)
    m.note = 'clipboard kept; search, keyword, recents, arrows, esc, mouse ok (click gave %s)' % got


TESTS = {'emoji_pick': picker}
