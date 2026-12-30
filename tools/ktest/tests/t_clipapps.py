# clipboard between kurono's own apps: terminal, editor, files.
import time, base64, hashlib, shutil, os
from klib import Bad
STATE = 'term'
BUDGET = 90
UNI = 'häl ÄÖÜ مرحبا 😀 end\nzweite Zeile\n'
PROOF = os.environ.get('KTEST_PROOF', '$HOME/kw/clipwork/proof')


def proof(t, name):
    os.makedirs(PROOF, exist_ok=True)
    shutil.copyfile(t.m.snap(name), '%s/%s.png' % (PROOF, name))


def done(t):
    mark = t.m.mark()
    t.m.type('k echo read\n')
    t.m.expect(r'@@read', 20, 'the terminal is behind', after=mark)


def btn(m, b, down):
    m.cmd('input-send-event', {'events': [{'type': 'btn', 'data': {'button': b, 'down': down}}]})
    time.sleep(0.05)


def editor(t):
    """terminal -> editor -> terminal, byte for byte, with the editor's right click menu"""
    t.m.type("printf '\\033]52;c;%s\\a'\n" % base64.b64encode(UNI.encode()).decode(), gap=0.004)
    done(t)
    mark = t.m.mark()
    t.m.click(553, 760)
    t.m.expect(r'\[kui\] editor: open', 20, 'no editor', after=mark)
    time.sleep(7)
    proof(t, 'editor_open')
    t.m.key('ctrl', 'v')
    time.sleep(1)
    proof(t, 'editor_paste')
    t.m.key('ctrl', 'a')
    time.sleep(0.3)
    t.m.move(640, 400); time.sleep(0.1)
    btn(t.m, 'right', True); btn(t.m, 'right', False)
    time.sleep(0.8)
    proof(t, 'editor_menu')
    t.m.click(640 + 40, 400 + 4 + 28 + 14)     # Copy
    time.sleep(0.8)
    t.m.click(805, 760)                        # the terminal again
    time.sleep(2)
    t.m.type('cat >/tmp/e\n')
    time.sleep(0.6)
    t.m.key('ctrl', 'shift', 'v')
    time.sleep(1)
    t.m.key('ctrl', 'd')
    time.sleep(0.5)
    proof(t, 'editor_back')
    mark = t.m.mark()
    t.m.type('k md5sum /tmp/e\n')
    t.m.expect(hashlib.md5(UNI.encode()).hexdigest(), 8, 'the text came back different', after=mark)


TESTS = {'clip_editor': editor}
