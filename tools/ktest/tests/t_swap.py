# t_swap: kos swap, apps and drivers replaced while the system runs. the "new builds" are made on this PC
# from the pack files of the clone under test (a patched title, a wrong interface stamp, a cut file, a
# program that dies or shows no window) and fetched by the guest from the test web server.
import os, re, subprocess, time, shutil, threading
from klib import Bad, NotRun
from states import PORT

STATE = 'swap'
BUDGET = {'swap_keep': 300, 'swap_twenty': 150, 'swap_state': 150, 'swap_app': 60, 'swap_bad': 90}
HERE = os.path.dirname(os.path.realpath(__file__))
TREE = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
WEB = HERE + '/../web/swap'


def abi(kind):
    return subprocess.check_output(['sh', TREE + '/tools/swap/abi_id.sh', kind]).decode().strip()


def put(name, data):
    os.makedirs(WEB, exist_ok=True)
    p = WEB + '/' + name
    with open(p + '.%d' % threading.get_ident(), 'wb') as f:
        f.write(data)
    os.replace(p + '.%d' % threading.get_ident(), p)


def pack(name):
    p = TREE + '/build/pack/' + name
    if not os.path.exists(p):
        raise NotRun('no %s in the pack' % name)
    return open(p, 'rb').read()


def program(name, body, marker, abi_kind):
    """a tiny static program carrying a current interface stamp"""
    src = '''#include <fcntl.h>
#include <unistd.h>
#include <stdlib.h>
volatile const char stamp[] = "%s%s";
int main(void) { char c = stamp[0]; (void)c; %s }
''' % (marker, abi(abi_kind), body)
    os.makedirs(WEB, exist_ok=True)
    c = WEB + '/%s.%d.src.c' % (name, threading.get_ident())
    open(c, 'w').write(src)
    subprocess.run(['musl-gcc', '-static', '-no-pie', '-Os', '-s', c, '-o', c[:-2]], check=True)
    put(name, open(c[:-2], 'rb').read())
    os.unlink(c)
    os.unlink(c[:-2])


PROBE = ('const char* p = getenv("KUI_PROBE"); if (p) { int fd = open(p, O_WRONLY|O_CREAT|O_TRUNC, 0644); '
         'if (write(fd, "calculator", 10) < 0) {} close(fd); return 42; } ')


def make_apps():
    calc = pack('KUICALC.ELF')
    new = calc.replace(b'Calculator', b'Calculatr2')
    if new == calc:
        raise NotRun('no title to change in KUICALC.ELF')
    put('calc.new', new)
    put('calc.same', calc)
    stamp = b'KURONO-APPABI:' + abi('app').encode()
    if stamp not in calc:
        raise Bad('the app carries no interface stamp')
    put('calc.abi', new.replace(stamp, b'KURONO-APPABI:' + b'0' * 16))
    put('calc.cut', new[:len(new) // 2])
    put('calc.junk', os.urandom(20000))
    program('calc.crash', PROBE + 'usleep(300000); abort();', 'KURONO-APPABI:', 'app')
    program('calc.mute', PROBE + 'for (;;) pause();', 'KURONO-APPABI:', 'app')


class G:
    """the guest's shell: run a line, get its output back from the serial log"""
    def __init__(self, t):
        self.m = t.m

    def sh(self, line, timeout=30):
        m = self.m
        mark = m.mark()
        m.type('k %s\n' % line, 0.008)
        m.expect(r'@@end', timeout, 'no end of: ' + line, after=mark)
        return '\n'.join(x.strip() for x in re.findall(r'@@(?!end)(.*?)(?=\s*@@|$)', m.text()[mark:], re.M))

    def launch(self, what):
        """start an app and come back to the terminal (the new window takes the keys)"""
        m = self.m
        mark = m.mark()
        # with a path the launch runs the program to its end: in the background then
        m.type('kos app launch %s%s sleep 3; kos win focus Terminal; echo launched-end >/dev/kmsg\n' % (what, ' >/dev/null &' if ' ' in what else ';'), 0.008)
        m.expect(r'kmsg\][^\n]*launched-end', 30, 'the launch of %s did not finish' % what, after=mark)
        time.sleep(0.3)

    def get(self, name, to=None):
        self.sh('wget -q -O /home/user/%s http://10.0.2.100:%d/swap/%s' % (to or name, PORT, name), 40)
        return '/home/user/' + (to or name)

    def swap(self, args, timeout=130):
        return self.sh('kos swap ' + args, timeout)

    def windows(self):
        """{title: (id, x, y, w, h, state)}"""
        out = {}
        for line in self.sh('kos win list').split('\n'):
            r = re.match(r'\s*(\d+)\s+(\S+)\s+(?:yes\s+)?(-?\d+),(-?\d+)\s+(\d+)x(\d+)\s+(.+?)\s*$', line)
            if r:
                out[r.group(7)] = (int(r.group(1)), int(r.group(3)), int(r.group(4)), int(r.group(5)), int(r.group(6)), r.group(2))
        return out

    def window(self, title, t=10.0):
        end = time.time() + t
        while True:
            w = self.windows()
            if title in w:
                return w[title]
            if time.time() > end:
                raise Bad('no window "%s" (there are: %s)' % (title, ', '.join(w)))
            time.sleep(0.5)

    def open(self, app, title):
        self.launch(app)
        self.window(title, 15)
        time.sleep(0.5)

    def over(self, title, fn, secs=4):
        """give another window the keys, do fn there, come back to the terminal"""
        m = self.m
        mark = m.mark()
        m.type('kos win focus %s; sleep %d; kos win focus Terminal; echo over-end >/dev/kmsg\n' % (title, secs), 0.008)
        time.sleep(1.2)
        fn()
        m.expect(r'kmsg\][^\n]*over-end', secs + 20, 'the terminal did not get the keys back', after=mark)
        time.sleep(0.3)

    def census(self):
        r = re.search(r'census: windows=(\d+) wl_clients=(\d+) surfaces=(\d+) apps=(\d+) used_kb=(\d+)', self.swap('status'))
        if not r:
            raise Bad('no census')
        return [int(x) for x in r.groups()]

    def drag(self, x, y, dx, dy):
        m = self.m
        m.move(x, y)
        time.sleep(0.15)
        btn = lambda down: m.cmd('input-send-event', {'events': [{'type': 'btn', 'data': {'button': 'left', 'down': down}}]})
        btn(True)
        for i in range(1, 9):
            time.sleep(0.05)
            m.move(x + dx * i // 8, y + dy * i // 8)
        time.sleep(0.1)
        btn(False)
        time.sleep(0.8)


def expect_in(text, what, why):
    if not re.search(what, text):
        raise Bad('%s: %s' % (why, text.replace('\n', ' | ')[:300] or '(nothing)'))


def app_swap(t):
    """an app is swapped for a visibly changed build, its window returns at the same place; back undoes it"""
    make_apps()
    g = G(t)
    new = g.get('calc.new')
    g.open('calculator', 'Calculator')
    w = g.window('Calculator')
    for attempt in (1, 2):
        g.over('Calculator', lambda: g.drag(w[1] + w[3] // 2, w[2] + 18, 320, 90))
        before = g.window('Calculator')
        if before[1:3] != w[1:3]:
            break
    if before[1:3] == w[1:3]:
        raise NotRun('the calculator window did not move')
    t0 = time.time()
    out = g.swap('app calculator ' + new)
    t.note += ' swap %.1f s;' % (time.time() - t0)
    expect_in(out, r'swapped calculator for this session', 'the swap did not happen')
    after = g.window('Calculatr2')
    if 'Calculator' in g.windows():
        raise Bad('the old window is still there')
    if after[1:5] != before[1:5]:
        raise Bad('the window moved: %s -> %s' % (before[1:5], after[1:5]))
    expect_in(g.swap('back calculator'), r'back: calculator', 'going back failed')
    g.window('Calculator')


def app_bad(t):
    """files that are not a usable build are refused or rolled back, the running one is untouched or returns"""
    make_apps()
    g = G(t)
    for n in ('calc.new', 'calc.abi', 'calc.cut', 'calc.junk', 'calc.crash', 'calc.mute'):
        g.get(n)
    g.open('calculator', 'Calculator')
    before = g.window('Calculator')
    for n, why in (('calc.junk', r'not a program'), ('calc.cut', r'cut off'), ('calc.abi', r'swap the kernel')):
        expect_in(g.swap('app calculator /home/user/' + n), r'not swapped.*' + why, n + ' was not refused')
        if g.window('Calculator')[0] != before[0]:
            raise Bad(n + ' restarted the running app')
    expect_in(g.swap('app files /home/user/calc.new'), r"is the app 'calculator', not files", 'an app under the wrong name got through')
    for n, why in (('calc.crash', r'stopped right after starting'), ('calc.mute', r'no window in')):
        out = g.swap('app calculator /home/user/' + n)
        expect_in(out, r'not swapped.*' + why + r'.*previous version is back', n + ' did not fall back')
        after = g.window('Calculator')
        if after[1:5] != before[1:5]:
            raise Bad('after the fallback the window is elsewhere: %s -> %s' % (before[1:5], after[1:5]))
    

def app_state(t):
    """files keeps its folder, settings its page; unsaved text is never lost"""
    g = G(t)
    g.sh('cp /system/apps/files /home/user/files.new')
    g.sh('cp /system/apps/settings /home/user/settings.new')
    g.sh('cp /system/apps/texteditor /home/user/edit.new')
    g.launch('files')
    w = g.window('Files', 15)
    g.over('Files', lambda: t.m.click(w[1] + 62, w[2] + 172))   # Documents in the sidebar
    mark = t.m.mark()
    expect_in(g.swap('app files /home/user/files.new'), r'swapped files', 'files was not swapped')
    t.m.expect(r'\[swap\] files state: [^\n]*Documents', 2, 'files saved no folder', after=mark)
    mark = t.m.mark()
    expect_in(g.swap('app files /home/user/files.new'), r'swapped files', 'files was not swapped again')
    t.m.expect(r'\[swap\] files state: [^\n]*Documents', 2, 'the folder did not come back after a swap', after=mark)
    g.sh('kos win close Files')
    g.launch('settings')
    g.window('Settings', 15)
    time.sleep(1.5)
    w = g.window('Settings')
    g.over('Settings', lambda: t.m.click(w[1] + 70, w[2] + 236))   # a page in the sidebar
    mark = t.m.mark()
    expect_in(g.swap('app settings /home/user/settings.new'), r'swapped settings', 'settings was not swapped')
    page = t.m.expect(r'\[swap\] settings state: (\w+)', 2, 'settings saved no page', after=mark).group(1)
    time.sleep(1.0)
    mark = t.m.mark()
    expect_in(g.swap('app settings /home/user/settings.new'), r'swapped settings', 'settings was not swapped again')
    again = t.m.expect(r'\[swap\] settings state: (\w+)', 2, 'settings saved no page', after=mark).group(1)
    if again != page:
        raise Bad('the settings page did not come back: %s then %s' % (page, again))
    t.note += ' settings page %s kept;' % page
    g.sh('kos win close Settings')
    # unsaved text
    g.sh('sh -c "echo one > /home/user/doc.txt"')
    g.launch('texteditor /home/user/doc.txt')
    end = time.time() + 15
    title = None
    while not title and time.time() < end:
        title = next((n for n in g.windows() if 'doc.txt' in n), None)
    if not title:
        raise Bad('no editor window')
    time.sleep(1.0)
    w = g.window(title)

    def write():
        t.m.click(w[1] + w[3] // 2 + 80, w[2] + w[4] // 2)
        time.sleep(0.4)
        t.m.type('unsaved')
        time.sleep(0.5)
    g.over('doc', write, 5)
    out = g.swap('app texteditor /home/user/edit.new', 40)
    expect_in(out, r'waiting for you', 'the editor with unsaved text was not waited for')
    if not any('doc.txt' in n for n in g.windows()):
        raise Bad('the editor with unsaved text is gone')
    g.swap('cancel')
    time.sleep(1.0)
    expect_in(g.swap('status'), r'left as it is', 'cancel did not end the wait')
    if 'unsaved' in g.sh('cat /home/user/doc.txt'):
        raise Bad('the file was written without asking')


def app_keep(t):
    """keep survives a restart, going back survives one too"""
    make_apps()
    g = G(t)
    new = g.get('calc.new')
    expect_in(g.swap('keep calculator'), r'not kept', 'kept something that was never swapped')
    expect_in(g.swap('app calculator ' + new), r'swapped calculator', 'swap failed')
    if 'Calculatr2' in g.windows():
        raise Bad('an app that was not running stayed open')
    expect_in(g.swap('keep calculator'), r'kept: calculator', 'keep failed')
    restart(t, g)
    g.open('calculator', 'Calculatr2')
    expect_in(g.swap('back calculator'), r'back: calculator.*also after a restart', 'back after keep failed')
    g.window('Calculator')
    restart(t, g)
    g.open('calculator', 'Calculator')


def restart(t, g):
    g.sh('sync')
    # a boot killed before the watch confirms it (60 s) counts as failed; two of those open recovery
    t.m.expect(r'\[bootcfg\] desktop confirmed', 90, 'the boot was never confirmed')
    time.sleep(2.0)
    # a second cold start looks for the firmware variables next to the first one's
    if not os.path.exists(t.m.d + '/vars'):
        shutil.copyfile(t.m.vf, t.m.d + '/vars')
    t.cold()
    g.m = t.m
    t.m.expect(r'ring-3 terminal start', 90, 'no terminal after the restart')
    time.sleep(3)
    mark = t.m.mark()
    t.m.type('k(){ "$@" 2>&1|sed s/^/@@/ >/dev/kmsg; echo @@end >/dev/kmsg; }\nk echo ready; clear\n')
    t.m.expect(r'@@ready', 15, 'the shell did not answer', after=mark)


def app_twenty(t):
    """twenty swaps in a row leave no window, client, process or memory behind"""
    make_apps()
    g = G(t)
    a, b = g.get('calc.new'), g.get('calc.same')
    g.open('calculator', 'Calculator')
    times = []
    for i in range(20):
        t0 = time.time()
        expect_in(g.swap('app calculator ' + (a if i % 2 == 0 else b)), r'swapped calculator', 'swap %d failed' % (i + 1))
        times.append(time.time() - t0)
        if i == 3:
            time.sleep(8)
            early = g.census()
    time.sleep(8)
    late = g.census()
    t.note += ' 20 swaps, %.1f s each; windows %d->%d clients %d->%d surfaces %d->%d apps %d->%d used %d->%d MB;' % (
        sum(times) / 20, early[0], late[0], early[1], late[1], early[2], late[2], early[3], late[3], early[4] // 1024, late[4] // 1024)
    if late[:4] != early[:4]:
        raise Bad('something is left behind: %s -> %s' % (early, late))
    if late[4] - early[4] > 24 * 1024:
        raise Bad('memory grew by %d MB over 16 swaps' % ((late[4] - early[4]) // 1024))


TESTS = {'swap_app': app_swap, 'swap_bad': app_bad, 'swap_state': app_state, 'swap_keep': app_keep, 'swap_twenty': app_twenty}
