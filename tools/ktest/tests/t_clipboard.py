# clipboard: kurono's ring-3 terminal. selecting, copying, pasting, osc 52, large text.
import time, base64, os, shutil
from klib import Bad
STATE = 'term'
BUDGET = 120

UNI = 'häl ÄÖÜ مرحبا 😀 end'


PROOF = os.environ.get('KTEST_PROOF', '$HOME/kw/clipwork/proof')


def proof(t, name):
    os.makedirs(PROOF, exist_ok=True)
    shutil.copyfile(t.m.snap(name), '%s/%s.png' % (PROOF, name))


def red_cell(m):
    """left top pixel of the red marker block the shell printed"""
    w, h, rgb = m.screen()
    for y in range(0, h):
        row = rgb[y * w * 3:(y + 1) * w * 3]
        x = 0
        while True:
            i = row.find(bytes((205, 49, 49)), x)
            if i < 0:
                break
            if i % 3 == 0 and row[i:i + 30] == bytes((205, 49, 49)) * 10:
                return i // 3, y
            x = i + 1
    return None


def marker(t, text):
    t.m.type("clear; printf '\\033[41m    \\033[0m%s\\n'\n" % text)
    for _ in range(60):
        p = red_cell(t.m)
        if p:
            time.sleep(0.2)
            return red_cell(t.m)
        time.sleep(0.05)
    t.m.snap('nomarker')
    raise Bad('no red marker on the screen')


def btn(m, b, down):
    m.cmd('input-send-event', {'events': [{'type': 'btn', 'data': {'button': b, 'down': down}}]})
    time.sleep(0.05)


def drag(m, x0, y0, x1, y1):
    m.move(x0, y0); time.sleep(0.08)
    btn(m, 'left', True)
    for i in range(1, 6):
        m.move(x0 + (x1 - x0) * i // 5, y0 + (y1 - y0) * i // 5); time.sleep(0.04)
    btn(m, 'left', False)
    time.sleep(0.25)


def paste_line(t, keys=('ctrl', 'shift', 'v')):
    mark = t.m.mark()
    t.m.type('k echo ')
    t.m.key(*keys)
    time.sleep(0.4)
    t.m.type('\n')
    t.m.expect(r'@@end', 6, 'the shell did not answer', after=mark)
    return t.m.text()[mark:]


def osc52(t, data):
    """the shell puts data on the clipboard the way opencode and claude code do"""
    esc = ''.join('\\x%02x' % b for b in base64.b64encode(data))
    t.m.type("printf '\\033]52;c;%s\\a'\n" % ''.join(chr(c) for c in base64.b64encode(data)), gap=0.004)
    time.sleep(0.6)


def select_drag_copy(t):
    """drag over a word on the screen, ctrl+shift+c, paste it"""
    x, y = marker(t, 'SELECTME tail')
    drag(t.m, x + 4 * 8 + 1, y + 6, x + 12 * 8 - 3, y + 6)
    t.m.snap('selected')
    t.m.key('ctrl', 'shift', 'c')
    time.sleep(0.3)
    out = paste_line(t)
    if '@@SELECTME\n' not in out:
        raise Bad('pasted %r' % out[-200:])


def select_word_ctrl_c(t):
    """double click takes the word, ctrl+c copies it instead of interrupting, shift+insert pastes"""
    x, y = marker(t, 'alpha bravo-word charlie')
    bx = x + (4 + 9) * 8
    t.m.move(bx, y + 6); time.sleep(0.08)
    for _ in range(2):
        btn(t.m, 'left', True); btn(t.m, 'left', False)
    time.sleep(0.3)
    t.m.snap('word')
    t.m.key('ctrl', 'c')
    time.sleep(0.3)
    out = paste_line(t, ('shift', 'insert'))
    if '@@bravo-word\n' not in out:
        raise Bad('pasted %r' % out[-200:])


def middle_click(t):
    """selecting is enough: the middle button pastes the selection"""
    x, y = marker(t, 'MIDDLE')
    drag(t.m, x + 4 * 8 + 1, y + 6, x + 10 * 8 - 3, y + 6)
    mark = t.m.mark()
    t.m.type('k echo ')
    t.m.move(x + 40, y + 60); time.sleep(0.1)
    btn(t.m, 'middle', True); btn(t.m, 'middle', False)
    time.sleep(0.4)
    t.m.type('\n')
    t.m.expect(r'@@MIDDLE\n', 6, 'middle click did not paste the selection', after=mark)


def right_menu(t):
    """the right click menu copies and pastes"""
    x, y = marker(t, 'MENUWORD')
    drag(t.m, x + 4 * 8 + 1, y + 6, x + 12 * 8 - 3, y + 6)
    t.m.move(x + 200, y + 40); time.sleep(0.1)
    btn(t.m, 'right', True); btn(t.m, 'right', False)
    time.sleep(0.6)
    t.m.snap('menu')
    t.m.click(x + 200 + 40, y + 40 + 4 + 14)          # Copy
    time.sleep(0.4)
    mark = t.m.mark()
    t.m.type('k echo ')
    t.m.move(x + 200, y + 100); time.sleep(0.1)
    btn(t.m, 'right', True); btn(t.m, 'right', False)
    time.sleep(0.8)
    proof(t, 'term_menu')
    t.m.click(x + 200 + 40, y + 100 + 4 + 28 + 14)    # Paste
    time.sleep(0.8)
    proof(t, 'term_menu_pasted')
    t.m.type('\n')
    t.m.expect(r'@@MENUWORD\n', 6, 'menu copy and paste did not work', after=mark)


def ctrl_c_interrupts(t):
    """with nothing selected ctrl+c still interrupts"""
    t.m.type('sleep 30\n')
    time.sleep(0.8)
    t.m.key('ctrl', 'c')
    mark = t.m.mark()
    t.m.type('k echo alive\n')
    t.m.expect(r'@@alive', 4, 'ctrl+c did not interrupt sleep', after=mark)


def osc52_unicode(t):
    """osc 52: umlauts, arabic and emoji arrive byte for byte"""
    osc52(t, UNI.encode())
    out = paste_line(t)
    if '@@' + UNI + '\n' not in out:
        raise Bad('pasted %r' % out[-200:])


def multi_line(t):
    """several lines stay several lines"""
    osc52(t, b'one two\nthree\n\nfour\n')
    t.m.type('cat >/tmp/m\n')
    time.sleep(0.5)
    t.m.key('ctrl', 'shift', 'v')
    time.sleep(0.8)
    t.m.key('ctrl', 'd')
    time.sleep(0.3)
    mark = t.m.mark()
    t.m.type('k md5sum /tmp/m\n')
    import hashlib
    t.m.expect(hashlib.md5(b'one two\nthree\n\nfour\n').hexdigest(), 6, 'the lines changed', after=mark)


def one_megabyte(t):
    """1 MB of text copied and pasted whole"""
    t.m.type('head -c 786000 /dev/urandom | base64 >/tmp/big; k md5sum /tmp/big\n')
    mark = t.m.mark()
    t.m.expect(r'@@[0-9a-f]{32}', 20)
    want = None
    import re
    want = re.findall(r'@@([0-9a-f]{32})  /tmp/big', t.m.text())[-1]
    t.m.type("{ printf '\\033]52;c;'; base64 /tmp/big | tr -d '\\n'; printf '\\a'; }\n")
    time.sleep(8)
    t.m.type('cat >/tmp/out\n')
    time.sleep(1)
    t.m.key('ctrl', 'shift', 'v')
    size = None
    for i in range(30):
        time.sleep(3)
        t.m.snap('big')
        if t.m.screen()[2] == t.m.screen()[2]:
            break
    time.sleep(6)
    t.m.key('ctrl', 'd')
    time.sleep(1)
    mark = t.m.mark()
    t.m.type('k md5sum /tmp/out; k wc -c /tmp/out /tmp/big\n')
    t.m.expect(r'@@\s*\d+ total', 30, 'no size', after=mark)
    out = t.m.text()[mark:]
    if want not in out:
        raise Bad('the paste differs: %r' % out[-300:])


TESTS = {'clip_drag': select_drag_copy, 'clip_word': select_word_ctrl_c, 'clip_middle': middle_click,
         'clip_menu': right_menu, 'clip_int': ctrl_c_interrupts, 'clip_unicode': osc52_unicode,
         'clip_lines': multi_line, 'clip_1mb': one_megabyte}
