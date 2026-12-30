# clipboard history, what it must not record: copies made while the screen is locked or an approval
# screen is up, and a wayland program's secret copy. and that a plain wayland copy is recorded.
import base64, os, subprocess, threading, time
from klib import Bad
from states import PORT
STATE = 'term'
BUDGET = 150
HERE = os.path.dirname(os.path.realpath(__file__))


def client():
    """the wayland client, built beside the test pages the guest can fetch from"""
    out = HERE + '/../web/wlclip'
    src = HERE + '/../data/wlclip.c'
    if not os.path.exists(out) or os.path.getmtime(out) < os.path.getmtime(src):
        tmp = '%s.%d' % (out, threading.get_ident())        # three tests may build it at once
        subprocess.check_call(['musl-gcc', '-static', '-s', '-O2', '-o', tmp, src])
        os.replace(tmp, out)


def seq(text):
    return "printf '\\033]52;c;%s\\a'" % base64.b64encode(text.encode()).decode()


def count(m):
    mark = m.mark()
    m.key('meta_l', 'v', hold=0.08)
    n = int(m.expect(r'\[cliphist\] open n=(\d+)', 20, 'super+v opened nothing', after=mark).group(1))
    time.sleep(1.0)
    m.key('esc')
    time.sleep(1.0)
    return n


def wayland(t):
    """a wayland program's copy is listed; one marked secret is not"""
    m = t.m
    client()
    mark = m.mark()
    m.type('clear; curl -s -o /tmp/wlclip http://10.0.2.100:%d/wlclip; chmod +x /tmp/wlclip; k echo got\n' % PORT)
    m.expect(r'@@got', 30, 'the client was not fetched', after=mark)
    before = count(m)
    for args, more, what in (('from-wayland', 1, 'a wayland copy'), ('a-password secret', 0, 'a secret copy')):
        mark = m.mark()
        m.type('clear; /tmp/wlclip %s >/dev/null &\n' % args)
        m.expect(r'\[clip\] set_selection src=', 20, 'the client did not copy', after=mark)
        time.sleep(3)
        n = count(m)
        if n != before + more:
            raise Bad('%s: %d entries, expected %d' % (what, n, before + more))
        before = n
    m.note = 'wayland copy listed, secret one not'


def admin(t):
    """nothing is recorded while an approval screen is up"""
    m = t.m
    m.type('clear; %s; k echo ok\n' % seq('before-the-prompt'))
    m.expect(r'@@ok', 30, 'no answer')
    before = count(m)
    mark = m.mark()
    m.type('clear; (sleep 4; %s; k echo copied) & k kos set set clipboard.history 1\n' % seq('under-the-prompt'))
    m.expect(r'\[admin\] prompt:', 30, 'no approval asked', after=mark)
    m.expect(r'@@copied', 15, 'the background copy did not run while the prompt was up', after=mark)
    time.sleep(1.5)
    m.key('right', hold=0.07)          # Enter alone says no now
    m.key('ret')
    m.expect(r'\[kos\] setting changed', 30, 'not approved', after=mark)
    time.sleep(2)
    n = count(m)
    if n != before:
        raise Bad('%d entries, expected %d: a copy under the approval screen was recorded' % (n, before))
    m.note = 'copy under the approval screen not recorded'


def locked(t):
    """nothing is recorded while the screen is locked"""
    m = t.m
    m.type('clear; %s; k echo ok\n' % seq('before-the-lock'))
    m.expect(r'@@ok', 30, 'no answer')
    before = count(m)
    mark = m.mark()
    m.type('clear; (sleep 4; %s; k echo copied) &\n' % seq('while-locked'))
    m.key('meta_l', 'l', hold=0.08)
    m.expect(r'\[lock\] lock screen up', 15, 'the screen did not lock', after=mark)
    m.expect(r'@@copied', 20, 'the background copy did not run while locked', after=mark)
    time.sleep(1.5)
    m.key('ret')                       # wake the field, then the account's password
    time.sleep(1.0)
    m.type('user\n', gap=0.05)
    m.expect(r'\[lock\] signed in', 20, 'not signed in again', after=mark)
    time.sleep(3)
    n = count(m)
    if n != before:
        raise Bad('%d entries, expected %d: a copy while locked was recorded' % (n, before))
    m.note = 'copy while locked not recorded'


TESTS = {'hist_wayland': wayland, 'hist_admin': admin, 'hist_locked': locked}
