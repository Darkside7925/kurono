# colour emoji and symbols: terminal cells, cursor and copying, file names, a notification, firefox.
import os, re, shutil, time
from klib import Bad

STATE = 'emterm'
BUDGET = 300
PROOF = '$HOME/kw/semoji/proof'

EMOJI = ['\U0001F600', '\U0001F44D\U0001F3FD', '\U0001F468\u200D\U0001F469\u200D\U0001F467', '\U0001F1EF\U0001F1F5',
         '1\uFE0F\u20E3', '\u2764\uFE0F', '\U0001F680', '\u2705']
SYMBOLS = ['\u2192', '\u2211', '\u221A', '\u20AC', '\u20B9', '\u2591', '\u253C', '\u03A9', '\u05E2', '\u4E2D',
           '\u30A2', '\u0E01', '\u2318', '\u2713', '\u23CE', '\u2605']
RED = (205, 49, 49)


def esc(s):
    return ''.join('\\x%02x' % b for b in s.encode())


def proof(t, name):
    os.makedirs(PROOF, exist_ok=True)
    shutil.copyfile(t.m.snap(name), '%s/%s.png' % (PROOF, name))


def markers(m):
    """left top pixel of every red marker block, in reading order"""
    w, h, rgb = m.screen()
    out = []
    pat = bytes(RED) * 24
    for y in range(h):
        row = rgb[y * w * 3:(y + 1) * w * 3]
        i = row.find(pat)
        while i >= 0:
            x = i // 3
            if i % 3 == 0 and not any(abs(x - a) < 34 and 0 <= y - b < 24 for a, b in out):
                out.append((x, y))
            i = row.find(pat, i + 96)
    return out


def pixels(shot, x0, y0, x1, y1):
    w, h, rgb = shot
    return [tuple(rgb[(y * w + x) * 3:(y * w + x) * 3 + 3]) for y in range(y0, y1) for x in range(x0, x1)]


def coloured(px):
    return sum(1 for r, g, b in px if max(r, g, b) - min(r, g, b) > 90)


def show(t, text, n=2):
    t.m.type("clear; printf '%s'\n" % text, gap=0.004)
    for _ in range(600):      # a loaded host types slowly
        p = markers(t.m)
        if len(p) >= n:
            time.sleep(0.3)
            return markers(t.m)
        time.sleep(0.05)
    t.m.snap('nomarker')
    raise Bad('the red markers did not appear')


def btn(m, down):
    m.cmd('input-send-event', {'events': [{'type': 'btn', 'data': {'button': 'left', 'down': down}}]})
    time.sleep(0.05)


def terminal(t):
    m = t.m
    mk = '\\033[41m    \\033[0m'
    p = show(t, mk + esc(''.join(EMOJI)) + mk + '\\n')
    x, y = p[0]
    shot = m.screen()
    for _ in range(100):                 # the pictures are read in the background and drawn when they are there
        if coloured(pixels(shot, x + 32, y, x + 48, y + 20)) >= 12:
            break
        time.sleep(0.1)
        shot = m.screen()
    proof(t, 'terminal_emoji')
    # two cells of 8 px per emoji, so the second marker is exactly behind them
    want = x + (4 + 2 * len(EMOJI)) * 8
    if p[1][1] != y or p[1][0] != want:
        raise Bad('cursor after the emoji at %s, expected x=%d y=%d' % (p[1], want, y))
    plain = []
    for i, e in enumerate(EMOJI):
        x0 = x + 32 + 16 * i
        px = pixels(shot, x0, y, x0 + 16, y + 20)
        # a picture has many shades; the family (grey figures) and the keycap (grey key) are not colourful
        if len(set(px)) < 20 or (i in (0, 3, 5, 6, 7) and coloured(px) < 12):
            plain.append('%r=%d/%d' % (e, len(set(px)), coloured(px)))
    if plain:
        raise Bad('not drawn in colour: ' + ', '.join(plain))
    # select them with the mouse, copy, paste back into a command
    m.move(x + 33, y + 8); time.sleep(0.1)
    btn(m, True)
    for k in range(1, 6):
        m.move(x + 33 + (want - 4 - x - 33) * k // 5, y + 8); time.sleep(0.05)
    btn(m, False)
    time.sleep(0.3)
    proof(t, 'terminal_selected')
    m.key('ctrl', 'shift', 'c'); time.sleep(0.3)
    mark = m.mark()
    m.type('clear; k echo ')
    m.key('ctrl', 'shift', 'v'); time.sleep(0.6)
    proof(t, 'terminal_pasted')
    m.type('\n')
    m.expect(r'@@end', 8, 'the shell did not answer', after=mark)
    got = re.search(r'@@(?!end)(.*)', m.text()[mark:])
    if not got or got.group(1).strip() != ''.join(EMOJI):
        raise Bad('copy and paste gave %r' % (got and got.group(1)))
    # symbols: each in its own two columns, none drawn as the missing-glyph box (u+e000 has none)
    line = mk + '  '.join(esc(s) for s in SYMBOLS) + '\\n' + mk + esc('\ue000') + mk + '\\n'
    p = show(t, line, 3)
    shot = m.screen()
    proof(t, 'terminal_symbols')
    (x, y), (bx, by) = p[0], p[1]

    def cell(cx, cy):
        return pixels(shot, cx, cy, cx + 14, cy + 20)
    box = cell(bx + 32, by)
    bad = []
    col = 4
    for s in SYMBOLS:
        c = cell(x + col * 8, y)
        col += (2 if s in '\u4E2D\u30A2' else 1) + 2
        if c == box or len(set(c)) < 2:
            bad.append('U+%04X' % ord(s))
    if bad:
        raise Bad('drawn as the box or not at all: ' + ' '.join(bad))
    m.note = 'emoji in colour, cursor, copy and %d symbols ok' % len(SYMBOLS)


def files_and_toast(t):
    m = t.m
    name = esc('\U0001F389 party \U0001F1EF\U0001F1F5 \u2192 \U0001F4C4 \u4E2D.txt')
    before = coloured(pixels(m.screen(), 900, 0, 1280, 200))
    mark = m.mark()
    m.type('clear; mkdir -p /home/user/em; touch "/home/user/em/$(printf \'%s\')"; k ls /home/user/em\n' % name, gap=0.004)
    m.expect(r'\?+ party [^\n]*txt', 10, 'the file with the emoji name was not made', after=mark)   # kmsg shows non-ascii as ?
    m.type('screenshot "$(printf \'/tmp/%s.bmp\')"\n' % esc('\U0001F389\U0001F600\U0001F680\u2764\uFE0F'), gap=0.004)
    # the command asks for an administrator's approval, itself drawn with the emoji
    m.expect(r'\[admin\] prompt:', 15, 'no approval asked', after=mark)
    time.sleep(1.5)
    proof(t, 'approval')
    m.key('ret')
    for _ in range(60):
        time.sleep(0.2)
        after = coloured(pixels(m.screen(), 900, 0, 1280, 200))
        if after > before + 150:
            break
    time.sleep(0.6)
    proof(t, 'toast')
    if after <= before + 150:
        raise Bad('no coloured notification (%d -> %d)' % (before, after))
    mark = m.mark()
    m.type('open /home/user/em\n')
    m.expect(r'\[admin\] prompt:', 15, 'no approval asked', after=mark)
    time.sleep(1.5)
    m.key('ret')
    time.sleep(5)
    shot = m.screen()
    proof(t, 'files')
    # the name row of the files window: the party popper and the flag
    c = coloured(pixels(shot, 362, 218, 500, 236))
    if c < 40:
        raise Bad('the file name has no coloured emoji: %d' % c)
    m.note = 'notification drawn in colour; look at files.png'


def bench(t):
    """text drawing times from a fresh start, and frame times while emoji scroll"""
    m = t.m
    t.cold()
    m = t.m
    m.expect(r'\[emojibench\] emoji [^\n]*width=\d+', 90, 'no benchmark lines')
    lines = re.findall(r'\[emojibench\] [^\n]*', m.text())
    os.makedirs(PROOF, exist_ok=True)
    open(PROOF + '/bench.txt', 'w').write('\n'.join(lines) + '\n')
    m.note = ' | '.join(l[13:] for l in lines)


def scroll(t):
    """frame times while a terminal scrolls plain text and emoji"""
    m = t.m
    out = []
    for name, text in (('plain', 'the quick brown fox jumps over the lazy dog 0123456789 and again'),
                       ('emoji', ' '.join(EMOJI) * 3)):
        mark = m.mark()
        t0 = time.time()
        m.type('clear; i=0; while [ $i -lt 4000 ]; do printf \'%s\\n\'; i=$((i+1)); done; k echo done-$i\n' % esc(text), gap=0.004)
        typed = time.time()
        m.expect(r'@@done-4000', 90, 'the loop did not finish', after=mark)
        secs = time.time() - typed
        seg = m.text()[mark:]
        cost = re.findall(r'\[fc(?:ost|slow)\][^\n]*', seg)
        out.append('%s: %.1f s for 4000 lines, %d fcost lines' % (name, secs, len(cost)))
        os.makedirs(PROOF, exist_ok=True)
        open(PROOF + '/fcost_%s.txt' % name, 'w').write('\n'.join(cost) + '\n')
    proof(t, 'terminal_scrolled')
    m.note = '; '.join(out)




TESTS = {'emoji_terminal': terminal, 'emoji_files_toast': files_and_toast, 'emoji_bench': bench,
         'emoji_scroll': scroll}
