# the clipboard history (super+v): order, search, delete, pin, clear all, limit, the off switch,
# a picture, and pasting into other programs.
import base64, os, re, shutil, time
from klib import Bad
STATE = 'term'
BUDGET = 200
PROOF = '$HOME/kw/semoji/proof'


def proof(t, name):
    os.makedirs(PROOF, exist_ok=True)
    shutil.copyfile(t.m.snap(name), '%s/%s.png' % (PROOF, name))


def done(m):
    mark = m.mark()
    m.type('clear; k echo ok\n')
    m.expect(r'pid=\d+: @@ok', 40, 'the terminal is behind', after=mark)


def copy(m, text):
    m.type("printf '\\033]52;c;%s\\a'\n" % base64.b64encode(text.encode()).decode(), gap=0.004)
    time.sleep(0.9)


def open_panel(m, keys=()):
    """super+v; returns the counts the panel logged"""
    mark = m.mark()
    m.key('meta_l', 'v', hold=0.08)
    got = m.expect(r'\[cliphist\] open n=(\d+) bytes=(\d+) blobs=(\d+)', 20, 'super+v opened nothing', after=mark)
    time.sleep(1.0)
    for k in keys:
        if isinstance(k, tuple):
            m.key(*k)
        else:
            m.key(k)
        time.sleep(0.25)
    return tuple(int(x) for x in got.groups())


def line_after(m, what):
    """type `k echo `, run what() (which pastes), return what the shell echoed"""
    m.type('clear; k echo ')
    time.sleep(0.5)
    what()
    time.sleep(1.5)
    mark = m.mark()
    m.type('\n')
    m.expect(r'pid=\d+: @@end', 30, 'no answer', after=mark)
    got = re.search(r'pid=\d+: @@(?!end)(.*)', m.text()[mark:])
    return got.group(1).strip() if got else ''


def pick(m, keys=()):
    def go():
        open_panel(m, keys)
        m.key('ret')
    return line_after(m, go)


def want(got, exp, what):
    if got != exp:
        raise Bad('%s: got %r, expected %r' % (what, got, exp))


def setting(m, v):
    mark = m.mark()
    m.type('clear; k kos set set clipboard.history %s\n' % v)
    m.expect(r'\[admin\] prompt:', 40, 'no approval asked', after=mark)
    time.sleep(1.5)
    m.key('ret')
    m.expect(r'\[kos\] setting changed: clipboard.history', 40, 'the setting was not changed', after=mark)
    time.sleep(1.5)


def order(t):
    """newest first; an old one pasted becomes the current one; search, delete, pin, clear all"""
    m = t.m
    for w in ('alpha', 'bravo', 'charlie'):
        copy(m, w)
    want(pick(m), 'charlie', 'the newest')
    want(pick(m, ('down', 'down')), 'alpha', 'the third')
    want(line_after(m, lambda: m.key('ctrl', 'shift', 'v')), 'alpha', 'the pasted old one is current')
    want(pick(m, ('b', 'r')), 'bravo', 'search')
    proof(t, 'hist_list')
    # delete the newest, the next one moves up
    def rm():
        open_panel(m, ('delete',))
        m.key('ret')
    want(line_after(m, rm), 'bravo', 'after delete')
    # pin bravo (now on top), clear all: only it stays
    open_panel(m, (('ctrl', 'p'),))
    proof(t, 'hist_pinned')
    m.key('shift', 'delete')
    time.sleep(0.5)
    m.key('esc')
    time.sleep(0.8)
    n = open_panel(m, ('esc',))[0]
    time.sleep(0.8)
    if n != 1:
        raise Bad('after clear all %d entries, expected the pinned one' % n)
    want(pick(m), 'bravo', 'the pinned one')
    m.note = 'order, current, search, delete, pin, clear all ok'


def limit(t):
    """30 copies keep the 25 newest; 200 copies leave no payload behind"""
    m = t.m
    m.type('clear; i=0; while [ $i -lt 30 ]; do i=$((i+1)); printf "\\033]52;c;$(printf item$i | base64)\\a"; sleep 0.25; done; k echo ok\n', gap=0.004)
    m.expect(r'pid=\d+: @@ok', 90, 'the loop did not finish')
    time.sleep(2)
    n, size, blobs = open_panel(m, ('pgdn', 'pgdn', 'pgdn', 'pgdn'))
    m.key('esc')
    time.sleep(0.8)
    if n != 25:
        raise Bad('%d entries after 30 copies' % n)
    want(pick(m, ('pgdn', 'pgdn', 'pgdn', 'pgdn')), 'item6', 'the oldest kept')
    mark = m.mark()
    m.type('clear; i=0; while [ $i -lt 200 ]; do i=$((i+1)); printf "\\033]52;c;$(printf many-$i-xxxxxxxxxxxxxxxx | base64)\\a"; sleep 0.1; done; k echo done\n', gap=0.004)
    m.expect(r'pid=\d+: @@done', 150, 'the loop did not finish', after=mark)
    time.sleep(3)
    n, size, blobs = open_panel(m, ())
    m.key('esc')
    time.sleep(0.8)
    # one payload per entry, plus at most the one the clipboard holds that is not listed
    if n != 25 or blobs > n + 2:
        raise Bad('after 200 copies: n=%d blobs=%d bytes=%d' % (n, blobs, size))
    m.note = 'limit 25; after 200 copies n=%d blobs=%d bytes=%d' % (n, blobs, size)


def off(t):
    """the setting turns it off and empties it"""
    m = t.m
    copy(m, 'before-off')
    setting(m, '0')
    done(m)
    copy(m, 'while-off')
    n = open_panel(m, ())[0]
    proof(t, 'hist_off')
    m.key('esc')
    time.sleep(0.8)
    if n:
        raise Bad('%d entries while off' % n)
    setting(m, '1')
    copy(m, 'after-on')
    want(pick(m), 'after-on', 'on again')
    m.note = 'off: nothing kept; on: records again'


def picture(t):
    """print screen is listed with a small picture"""
    m = t.m
    copy(m, 'words')
    m.key('print', hold=0.1)
    time.sleep(4)
    open_panel(m, ())
    time.sleep(3)
    proof(t, 'hist_picture')
    m.key('down')
    time.sleep(0.3)
    m.key('esc')
    m.note = 'look at hist_picture.png'


def editor(t):
    """a history entry pasted into the text editor"""
    m = t.m
    copy(m, 'for-the-editor')
    copy(m, 'newer-thing')
    mark = m.mark()
    m.click(51, 385, 2)
    time.sleep(6)
    open_panel(m, ('down',))
    m.key('ret')
    time.sleep(1.5)
    proof(t, 'hist_editor')
    m.note = 'look at hist_editor.png'


def rename(t):
    """a history entry pasted into the rename field in Files"""
    m = t.m
    m.type('mkdir -p /home/user/hr && touch /home/user/hr/old.txt; clear\n')
    time.sleep(2)
    copy(m, 'renamed-by-history.txt')
    copy(m, 'other')
    mark = m.mark()
    m.type('clear; open /home/user/hr\n')
    m.expect(r'\[admin\] prompt:', 40, 'no approval asked', after=mark)
    time.sleep(1.5)
    m.key('ret')
    time.sleep(8)
    m.click(400, 226)
    time.sleep(0.5)
    m.key('f2')
    time.sleep(0.8)
    m.key('ctrl', 'a')
    open_panel(m, ('down',))
    m.key('ret')
    time.sleep(1.5)
    proof(t, 'hist_rename')
    m.key('ret')
    time.sleep(1.5)
    proof(t, 'hist_renamed')
    m.note = 'look at hist_renamed.png'


TESTS = {'hist_order': order, 'hist_limit': limit, 'hist_off': off, 'hist_picture': picture,
         'hist_editor': editor, 'hist_rename': rename}
