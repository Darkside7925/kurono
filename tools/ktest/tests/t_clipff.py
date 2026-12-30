# clipboard between kurono and firefox (a linux program on kurono's wayland server).
import time, base64, shutil, os, re
from klib import Bad
STATE = 'ffclip'
BUDGET = 150
PROOF = '$HOME/kw/clipwork/proof'
UNI = 'häl ÄÖÜ مرحبا 😀 end\nzweite Zeile'


def proof(t, name):
    os.makedirs(PROOF, exist_ok=True)
    shutil.copyfile(t.m.snap(name), '%s/%s.png' % (PROOF, name))


def page_sum(s):
    h = 0
    for c in s:
        h = (h * 31 + ord(c)) & 0xFFFFFFFF
    return h


def title_for(s):
    return r'kclip:%d:%d:' % (len(s), page_sum(s))


def btn(m, b, down):
    m.cmd('input-send-event', {'events': [{'type': 'btn', 'data': {'button': b, 'down': down}}]})
    time.sleep(0.05)


def textarea(t, clear=True):
    t.m.click(600, 230)
    time.sleep(0.5)
    if clear:
        t.m.key('ctrl', 'a'); t.m.key('delete')
        t.m.type('q'); t.m.key('backspace')   # a new title, so the next one is seen as new
        time.sleep(0.6)


def terminal(t):
    """open a terminal over firefox from the dock"""
    mark = t.m.mark()
    t.m.click(473, 760)
    t.m.expect(r'ring-3 terminal start', 15, 'no terminal', after=mark)
    time.sleep(2.5)
    t.m.type('k(){ "$@" 2>&1|sed s/^/@@/ >/dev/kmsg; echo @@end >/dev/kmsg; }\nclear\n')
    time.sleep(1.5)


def osc52(t, data):
    t.m.type("printf '\\033]52;c;%s\\a'\n" % base64.b64encode(data).decode(), gap=0.004)
    time.sleep(0.8)
    done(t)


def done(t):
    """the shell has read everything typed so far"""
    mark = t.m.mark()
    t.m.type('k echo read\n')
    t.m.expect(r'@@read', 20, 'the terminal is behind', after=mark)


def to_firefox(t):
    t.m.click(860, 760)
    time.sleep(1.5)


def term_to_page(t):
    """terminal copy, pasted into a page with ctrl+v: umlauts, arabic, emoji, two lines"""
    terminal(t)
    osc52(t, UNI.encode())
    to_firefox(t)
    textarea(t)
    mark = t.m.mark()
    t.m.key('ctrl', 'v')
    t.m.expect(title_for(UNI), 8, 'the page did not get the text: %r' % re.findall(r'title [^\n]*kclip[^\n]*', t.m.text())[-2:], after=mark)
    proof(t, 'term_to_page')


def page_to_term(t):
    """copy in a page (ctrl+a ctrl+c), paste in the terminal; the page is gone by then or not"""
    textarea(t)
    t.m.type('from firefox 42')
    time.sleep(0.5)
    t.m.key('ctrl', 'a'); t.m.key('ctrl', 'c')
    time.sleep(0.8)
    terminal(t)
    mark = t.m.mark()
    t.m.type('k echo ')
    t.m.key('ctrl', 'shift', 'v')
    time.sleep(0.6)
    t.m.type('\n')
    t.m.expect(r'@@from firefox 42\n', 6, 'the terminal did not get it', after=mark)
    proof(t, 'page_to_term')


def address_bar(t):
    """paste into the address bar"""
    url = 'http://10.0.2.100:%s/clip.html?addr' % os.environ.get('KTEST_WEBPORT', '8317')
    terminal(t)
    osc52(t, url.encode())
    to_firefox(t)
    t.m.key('ctrl', 'l')
    # firefox gives the page the keys first: on a busy pc the paste reached the text box before the address bar had the focus
    time.sleep(1.5)
    mark = t.m.mark()
    t.m.key('ctrl', 'v')
    time.sleep(0.5)
    t.m.key('ret')
    t.m.expect(r'title [^\n]*kclip focus\?addr', 15, 'the address bar did not take the paste', after=mark)


def source_gone(t):
    """the copy stays after the program it came from closes"""
    terminal(t)
    osc52(t, b'still here after closing')
    t.m.type('exit\n')
    time.sleep(2)
    to_firefox(t)
    textarea(t)
    mark = t.m.mark()
    t.m.key('ctrl', 'v')
    t.m.expect(title_for('still here after closing'), 8, 'the copy went with the terminal', after=mark)


def big_to_page(t):
    """300 KB of text into a page"""
    terminal(t)
    t.m.type("head -c 225000 /dev/zero | tr '\\0' a | base64 -w 0 >/tmp/b; k wc -c /tmp/b\n")
    time.sleep(2)
    t.m.type("{ printf '\\033]52;c;'; base64 -w 0 /tmp/b; printf '\\a'; }\n")
    time.sleep(1)
    done(t)
    time.sleep(2)
    s = base64.b64encode(b'a' * 225000).decode()
    to_firefox(t)
    textarea(t)
    mark = t.m.mark()
    t.m.key('ctrl', 'v')
    t.m.expect(title_for(s), 30, 'the big paste is not whole: %r' % re.findall(r'title [^\n]*kclip:[^\n]*', t.m.text())[-1:], after=mark)


def screenshot_to_page(t):
    """print screen, then ctrl+v into the page gives the picture"""
    mark = t.m.mark()
    t.m.key('print')
    t.m.expect(r'\[screenshot\] saved', 10, 'no screenshot', after=mark)
    time.sleep(1.5)
    textarea(t)
    mark = t.m.mark()
    t.m.key('ctrl', 'v')
    t.m.expect(r'kimg:image/png:1280x800', 10, 'the page did not get the picture', after=mark)
    proof(t, 'screenshot_to_page')


def picture_history(t):
    """copy image in the page, it is in the clipboard list, a screenshot replaces it, the list brings it back"""
    t.m.move(60, 373); time.sleep(0.2)   # the page starts below our titlebar
    btn(t.m, 'right', True); btn(t.m, 'right', False)
    time.sleep(1.5)
    t.m.key('y')
    time.sleep(1.5)
    textarea(t)
    mark = t.m.mark()
    t.m.key('ctrl', 'v')
    t.m.expect(r'kimg:image/png:120x60', 10, 'copy image then paste did not give the image', after=mark)
    t.m.key('print')
    time.sleep(2.5)
    textarea(t)
    t.m.key('meta_l', 'v')
    time.sleep(1.2)
    proof(t, 'history')
    t.m.key('down')
    mark = t.m.mark()
    t.m.key('ret')
    t.m.expect(r'kimg:image/png:120x60', 10, 'the list did not paste the older picture', after=mark)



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


def drag(m, x0, y0, x1, y1):
    m.move(x0, y0); time.sleep(0.08)
    btn(m, 'left', True)
    for i in range(1, 6):
        m.move(x0 + (x1 - x0) * i // 5, y0 + (y1 - y0) * i // 5); time.sleep(0.04)
    btn(m, 'left', False)
    time.sleep(0.25)


def marker(t, text):
    t.m.type("clear; printf '\\033[41m    \\033[0m%s\\n'\n" % text)
    for _ in range(80):
        p = red_cell(t.m)
        if p:
            time.sleep(0.2); return red_cell(t.m)
        time.sleep(0.05)
    raise Bad('no marker')


def middle_to_page(t):
    """select in the terminal, middle click the page textarea"""
    terminal(t)
    x, y = marker(t, 'PASTED')
    drag(t.m, x + 4 * 8 + 1, y + 6, x + 10 * 8 - 3, y + 6)
    time.sleep(0.5)
    to_firefox(t)
    textarea(t)
    mark = t.m.mark()
    t.m.move(600, 230); time.sleep(0.2)
    btn(t.m, 'middle', True); btn(t.m, 'middle', False)
    t.m.expect(r'title [^\n]*kclip:6:', 10, 'middle click did not paste', after=mark)


TESTS = {'clipff_in': term_to_page, 'clipff_out': page_to_term, 'clipff_bar': address_bar, 'clipff_middle': middle_to_page, 'clipff_gone': source_gone, 'clipff_big': big_to_page, 'clipff_shot': screenshot_to_page, 'clipff_hist': picture_history}
