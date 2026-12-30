# t_hot: the kernel is swapped while the machine runs, and every bad kernel ends in the old one (src/hotswap).
# needs HPET messages for the hangs with interrupts off: ktest adds -global hpet.msi=on for these (QX).
import os, re, subprocess, threading, time
from klib import Bad, NotRun, sh, fatmount
from states import PORT
import klib

STATE = 'hot'
HERE = os.path.dirname(os.path.realpath(__file__))
TREE = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
WEB = HERE + '/../web/swap'
KEPT, BACK = r'\[hot\] KEPT: ([^\n]*)\n', r'\[hot\] BACK[^\n]*'
# name: seconds until the old desktop has to be back, what the reason must say
BAD = {
    'panic0': (15, r'crashes at once'), 'fault0': (15, r'processor fault before'), 'hang0': (40, r'hung before'),
    'boot': (40, r'did not prove itself in time'), 'gui': (40, r'did not prove itself in time.*desktop'),
    'cli0': (45, r'processor 0 hangs with interrupts off'), 'cli1': (45, r'processor 1 hangs with interrupts off'),
    'cliall': (45, r'hung with interrupts off'), 'appanic': (20, r'second processor'),
    'black': (40, r'screen'), 'nokbd': (40, r'keyboard'), 'disk': (40, r'disk'), 'nodisk': (40, r'disk'),
    'image': (20, r'damaged before it started'),
    'panic10': (35, r'crashes after 10 s'), 'cli10': (50, r'stood still|hung with interrupts off|hangs with interrupts off'),
}
RESET = ('triple',)


# clock.conf holds the time of the last shutdown, every orderly one writes it
SUMS = """cd /home/user
find . -type f ! -path './.cache/*' ! -path './.kurono/hotswap/*' ! -name '*.log' ! -name .ash_history ! -name clock.conf | sort | tr '\\n' '\\0' | xargs -0 sha1sum > /home/user/.cache/hot.new
[ -f /home/user/.cache/hot.old ] || cp /home/user/.cache/hot.new /home/user/.cache/hot.old
sync
echo files $(wc -l < /home/user/.cache/hot.old)
diff /home/user/.cache/hot.old /home/user/.cache/hot.new | grep '^[-+][0-9a-f]'
"""


def put(name, data):
    """a file the guest fetches: whole or not at all, other tests write and read it at the same time"""
    os.makedirs(WEB, exist_ok=True)
    tmp = '%s/%s.%d' % (WEB, name, threading.get_ident())
    with open(tmp, 'wb') as f:
        f.write(data)
    os.replace(tmp, WEB + '/' + name)


class Hot:
    def __init__(self, t):
        self.t, self.m = t, t.m

    def sh(self, line, timeout=20):
        """a line for the shell in the terminal, its output comes back through the serial log. a number of its own
        ends it: the @@end of an earlier command can arrive late"""
        m = self.m
        mark = m.mark()
        self.nr = getattr(self, 'nr', 0) + 1
        m.type('k sh -c "echo bex-%d; %s; echo fix-%d"\n' % (self.nr, line.replace('"', '\\"'), self.nr), 0.008)
        # several lines arrive in one piece of the log, and other lines can stand between two pieces
        r = m.wait(r'@@bex-%d\b([\s\S]*?)@@fix-%d\b' % (self.nr, self.nr), timeout, mark)
        if not r:
            raise Bad('no end of: ' + line[:80])
        m.wait(r'@@fix-%d\b[\s\S]*?@@end' % self.nr, 5, mark)
        return '\n'.join(x.split('\n')[0].strip() for x in r.group(1).split('@@')[1:])

    def shell(self):
        """the terminal that came back: teach its shell k again"""
        m = self.m
        for _ in range(4):
            mark = m.mark()
            m.type('k(){ "$@" 2>&1|sed s/^/@@/ >/dev/kmsg; echo @@end >/dev/kmsg; }\nk echo ready\n', 0.008)
            if m.wait(r'@@ready', 6, mark):
                return
        raise Bad('the terminal that came back does not answer')

    def sums(self):
        """checksums of the user's files, kept on the machine itself. '' the first time and when all are the same, else what differs"""
        if not getattr(self, 'have', False):
            os.makedirs(WEB, exist_ok=True)
            put('hotsum.sh', SUMS.encode())
            self.sh('mkdir -p /home/user/.cache; wget -q -O /home/user/.cache/hotsum.sh http://10.0.2.100:%d/swap/hotsum.sh' % PORT)
            self.have = True
        r = self.sh('sh /home/user/.cache/hotsum.sh', 60)
        n = re.search(r'files (\d+)', r)
        if not n or int(n.group(1)) < 10:
            raise NotRun('no checksums: ' + r[:200])
        return re.sub(r'files \d+\n?', '', r).strip()

    def go(self, what='self', brk=''):
        m = self.m
        mark = m.mark()
        t0 = time.time()
        m.type('kos swap kernel %s %s\n' % (what, brk and 'break=' + brk), 0.004)
        r = m.wait(r'not swapped: [^\n]*|\[hot\] leaving for[^\n]*|could not be done', 60, mark)
        if not r or 'leaving' not in r.group(0):
            raise Bad('no swap: ' + (r.group(0) if r else 'nothing happened'))
        return mark, t0


def free(text):
    return int(re.findall(r'free MB (\d+)', text)[-1])


def one(t):
    """the same kernel takes over, the desktop and the terminal come back, files are the same"""
    h = Hot(t)
    h.sh('echo hello > /home/user/hot.txt; sync')
    h.sums()
    mark, t0 = h.go()
    t.m.expect(r'\[hot\] desktop', 30, 'no desktop', after=mark)
    t1 = time.time()
    r = t.m.expect(KEPT, 30, 'the new kernel did not prove itself', after=mark)
    t.note += ' desktop %.1f s after the command; %s;' % (t1 - t0, r.group(1))
    t.m.expect(r'\[swap\] the session is back', 30, 'the windows did not come back', after=mark)
    time.sleep(1)
    h.shell()
    a = h.sums()
    if a:
        raise Bad('files changed: ' + a[:300])
    if 'new kernel runs' not in h.sh('head -1 /home/user/.kurono/hotswap/last.txt'):
        raise Bad('last.txt does not say what happened')


def twenty(t, n=int(os.environ.get('HOT_N', '20'))):
    """one after the other; time and memory of each"""
    h = Hot(t)
    h.sh('echo hello > /home/user/hot.txt; sync')
    times, mem = [], []
    for i in range(n):
        mark, t0 = h.go()
        r = t.m.expect(KEPT, 45, 'swap %d: not proved' % (i + 1), after=mark)
        times.append(int(re.match(r'(\d+) ms', r.group(1)).group(1)))
        mem.append(free(r.group(1)))
        t.m.expect(r'\[swap\] the session is back', 30, 'swap %d: no windows' % (i + 1), after=mark)
        time.sleep(1.5)
        h.shell()
    print('ms to the desktop', times)
    print('free MB', mem)
    t.note += ' %d swaps, desktop after %d to %d ms, free MB %d to %d;' % (n, min(times), max(times), mem[0], mem[-1])
    if mem[1] - mem[-1] > 24:
        raise Bad('memory is lost: %s' % mem)


def bad(name):
    def test(t):
        secs, why = BAD[name]
        h = Hot(t)
        h.sh('echo hello > /home/user/hot.txt; sync')
        h.sums()
        mark, t0 = h.go('self', name)
        t.m.expect(BACK, secs + 20, 'the old kernel did not come back', after=mark)
        t.note += ' back after %.1f s;' % (time.time() - t0)
        t.m.expect(r'\[swap\] the session is back', 30, 'the windows did not come back', after=mark)
        time.sleep(1)
        h.shell()
        a = h.sums()
        if a:
            raise Bad('files changed: ' + a[:300])
        said = h.sh('head -9 /home/user/.kurono/hotswap/last.txt')
        r = re.search(r'reason=(.*)', said)
        t.note += ' "%s"' % (r.group(1)[:90] if r else said[:80])
        if not r or not re.search(why, r.group(1)):
            raise Bad('the reason does not say it: ' + said[:300])
    test.__doc__ = 'a new kernel that does "%s" ends in the old one' % name
    return test


def reset(name):
    def test(t):
        h = Hot(t)
        h.sh('echo hello > /home/user/hot.txt; sync')
        a = h.sums()
        h.go('self', name)
        t0 = time.time()
        while t.m.p.poll() is None:
            if time.time() - t0 > 70:
                raise Bad('the machine was never reset')
            time.sleep(0.2)
        t.note += ' reset after %.1f s;' % (time.time() - t0)
        h.m = t.cold()
        h.m.expect(BACK, 90, 'the start after it does not know what happened')
        h.m.expect(r'\[swap\] the session is back', 40, 'the windows did not come back')
        time.sleep(2)
        h.shell()
        a = h.sums()
        if a:
            raise Bad('files changed: ' + a[:300])
    test.__doc__ = 'a new kernel that does "%s" ends in a reset, and the cold start takes the old one' % name
    return test


def files(t):
    """wrong, cut off and foreign files are refused before anything closes"""
    h = Hot(t)
    os.makedirs(WEB, exist_ok=True)
    e = open(TREE + '/build/kurono_base.elf', 'rb').read()
    open(WEB + '/k.cut', 'wb').write(e[:len(e) * 2 // 3])
    open(WEB + '/k.junk', 'wb').write(os.urandom(3 << 20))
    open(WEB + '/k.old', 'wb').write(e.replace(b'KURONO-HOTSWAP:1', b'KURONO-HOTSWAP:9'))
    bare = e.replace(b'KURONO-DRIVER-TABLE:yes', b'KURONO-DRIVER-TABLE:non')
    if bare == e:
        raise NotRun('this build has no driver table')
    open(WEB + '/k.bare', 'wb').write(bare)
    for n, why in (('k.cut', 'cut off'), ('k.junk', 'not a kernel'), ('k.old', 'too old'), ('k.bare', 'no driver table')):
        for _ in range(3):                     # the test network drops a long download now and then
            if 'prematurely' not in h.sh('wget -q -O /home/user/k.elf http://10.0.2.100:%d/swap/%s' % (PORT, n), 90):
                break
        out = h.sh('kos swap kernel /home/user/k.elf', 60)
        if why not in out:
            raise Bad('%s: %s' % (n, out[:200]))
    if 'cannot read' not in h.sh('kos swap kernel /home/user/nothing'):
        raise Bad('a missing file')
    os.unlink(WEB + '/k.old'); os.unlink(WEB + '/k.cut'); os.unlink(WEB + '/k.junk'); os.unlink(WEB + '/k.bare')


def changed_kernel():
    """this build with other words in its panel: another build number, and to be seen"""
    e = open(TREE + '/build/kurono_base.elf', 'rb').read()
    n = e.replace(b'The new kernel runs', b'Kernel number two runs'[:19])
    if n == e:
        raise NotRun('no words to change')
    # the build number is the sum over the code: one byte of the padding between two functions
    at = n.find(b'\xcc' * 0 + b'\x66\x2e\x0f\x1f\x84\x00\x00\x00\x00\x00', 0x400000)
    if at > 0:
        n = n[:at + 5] + b'\x01' + n[at + 6:]
    os.makedirs(WEB, exist_ok=True)
    put('k.new', n)
    return 'http://10.0.2.100:%d/swap/k.new' % PORT


def from_file(t):
    """a changed kernel from a file, by kwork swap; then back to the old one, by command"""
    h = Hot(t)
    h.sh('mkdir -p /home/user/tree/src /home/user/tree/build; echo x > /home/user/tree/src/Makefile')
    h.sh('wget -q -O /home/user/tree/build/kurono_base.elf ' + changed_kernel(), 120)
    out = h.sh('kwork swap /home/user/tree', 40)
    if 'has not passed the tests' not in out:
        raise Bad('an untested kernel was not refused: ' + out[:200])
    h.sh('echo 2026-12-27 28 ok > /home/user/tree/build/kwork.tested; echo kernel - build/kurono_base.elf > /home/user/tree/build/kwork.changed')
    b0 = h.sh('kos crash 2>&1 | head -1; kos swap kernel status')
    mark = t.m.mark()
    t.m.type('kwork swap /home/user/tree\n', 0.008)
    t.m.expect(r'leaving for kurono_base.elf', 60, 'kwork swap did not swap', after=mark)
    t.m.expect(KEPT, 40, 'the changed kernel did not prove itself', after=mark)
    time.sleep(1.2)
    t.m.snap('second') if hasattr(t.m, 'snap') else None
    t.m.expect(r'\[swap\] the session is back', 30, after=mark)
    time.sleep(1)
    h.shell()
    said = h.sh('head -5 /home/user/.kurono/hotswap/last.txt')
    r = re.search(r'running_build=(\S+)[\s\S]*other_build=(\S+)', said)
    if not r or r.group(1) == r.group(2):
        raise Bad('not another kernel: ' + said)
    mark = t.m.mark()
    t.m.type('kos swap kernel back\n', 0.008)
    t.m.expect(KEPT, 60, 'going back did not work', after=mark)
    t.m.expect(r'\[swap\] the session is back', 30, after=mark)
    time.sleep(1)
    h.shell()
    r2 = re.search(r'running_build=(\S+)', h.sh('head -5 /home/user/.kurono/hotswap/last.txt'))
    if not r2 or r2.group(1) != r.group(2):
        raise Bad('back is not the kernel from before')
    t.note += ' %s to %s and back;' % (r.group(2), r.group(1))


def stop(t):
    """the Stop button: before anything closed, and nothing changes"""
    h = Hot(t)
    mark = t.m.mark()
    t.m.type('kos swap kernel self\n', 0.004)
    t.m.expect(r'the new kernel takes over|\[hot\]|swap', 20, after=mark)
    time.sleep(1.0)
    w = t.m.res[0]
    t.m.click(w // 2 + 260 - 16 - 48, 44 + 38)
    t.m.expect(r'\[hot\] called off: You pressed Stop', 10, 'Stop did not stop it', after=mark)
    time.sleep(4)
    if 'leaving for' in t.m.text()[mark:]:
        raise Bad('it went on')
    h.sh('echo still here')


def ask(t):
    """without the owner's yes nothing happens"""
    m = t.m
    mark = m.mark()
    m.type('kos swap kernel /home/user/build/kurono_base.elf\n', 0.008)
    m.expect(r'\[admin\] prompt: ', 8, 'no approval was asked', after=mark)
    time.sleep(1.0)
    m.snap('ask')
    if os.environ.get('HOT_PICTURES'):
        import shutil
        shutil.copyfile(m.d + '/ask.png', os.environ['HOT_PICTURES'] + '/hotswap-question.png')
    m.key('esc')
    time.sleep(2.0)
    if '[hot]' in m.text()[mark:]:
        raise Bad('the swap began although it was refused')


CLAUDE = """#!/bin/sh
# stands in for claude: shows what it was started with, keeps a line per start, works on
echo "claude stand-in: $*"
echo "start $*" >> /home/user/claude.said
echo "claude-start $*" > /dev/kmsg
while true; do sleep 1; done
"""


def session(t):
    """the terminal comes back with its text and folder, claude goes on by itself, programs return to their places"""
    h = Hot(t)
    m = t.m
    os.makedirs(WEB, exist_ok=True)
    put('claude.sh', CLAUDE.encode())
    h.sh('mkdir -p /home/user/job /home/user/b; wget -q -O /home/user/b/claude http://10.0.2.100:%d/swap/claude.sh; chmod 755 /home/user/b/claude' % PORT)
    h.sh('cp /home/user/b/claude /usr/bin/claude; echo rc $?; ls -l /usr/bin/claude; echo one > /home/user/doc.txt')
    h.sh('kos app launch texteditor /home/user/doc.txt >/dev/null 2>&1 & sleep 3; kos app launch calculator >/dev/null 2>&1 & sleep 6; kos win focus Terminal; sleep 1', 40)
    before = h.sh('kos win list')
    m.type('kos win focus Terminal; cd /home/user/job; echo words-to-keep\n', 0.008)
    time.sleep(1)
    mark = m.mark()
    m.type('(sleep 4; kos swap kernel self) & /home/user/b/claude --model opus --permission-mode plan hello there\n', 0.008)
    m.expect(r'claude-start --model opus', 10, 'the stand-in did not start', after=mark)
    m.expect(KEPT, 40, 'no swap', after=mark)
    k = m.mark()
    m.expect(r"claude-start --model opus --permission-mode plan --continue The kernel of this machine was swapped", 30, 'claude did not go on by itself', after=mark)
    m.expect(r'\[swap\] the session is back', 40, 'the windows did not come back', after=mark)
    time.sleep(1.5)
    m.snap('session') if hasattr(m, 'snap') else None
    m.key('ctrl', 'c')
    time.sleep(0.5)
    h.shell()
    if '/home/user/job' not in h.sh('pwd'):
        raise Bad('not in its folder')
    after = h.sh('kos win list')
    spot = lambda s: sorted(re.findall(r'(-?\d+,-?\d+\s+\d+x\d+)\s+(.+?)\s*$', s, re.M))
    t.note += ' %d windows;' % len(spot(after))
    if spot(before) != spot(after):
        raise Bad('windows differ: %s | %s' % (spot(before), spot(after)))
    txt = h.sh('cat /home/user/.kurono/hotswap/term.*.txt | grep -c words-to-keep')
    if not re.match(r'[1-9]', txt.strip()):
        raise Bad('the text of the terminal is lost')


def unsaved(t):
    """a program with unsaved text is waited for; Stop ends the swap and the text is still there"""
    h = Hot(t)
    m = t.m
    m.type('(sleep 9; kos swap kernel self) & kos app launch texteditor\n', 0.008)
    m.expect(r'ring-3 texteditor start', 10, 'no editor')
    time.sleep(3)
    m.click(700, 400)
    time.sleep(0.5)
    m.type('unsaved words')
    mark = m.mark()
    m.expect(r'\[swap\] waiting for you: texteditor', 20, 'the editor was not waited for', after=mark)
    time.sleep(1.5)
    m.snap('waiting')
    w = m.res[0]
    m.click(w // 2 + 260 - 16 - 48, 44 + 38)
    m.expect(r'\[hot\] called off', 10, 'Stop did not end the waiting', after=mark)
    time.sleep(3)
    if 'leaving for' in m.text()[mark:]:
        raise Bad('it went on')
    if 'texteditor exited' in m.text()[mark:]:
        raise Bad('the editor is gone, and the text with it')


FAKE = """#include <stdlib.h>
#include <string.h>
#include <unistd.h>
int main(int c, char** v) { char b[2000] = ""; for (int i = 1; i < c; i++) { strcat(b, v[i]); strcat(b, " "); } return system(b) >> 8; }
"""


def fake_claude(h):
    """a small program in claude's place: what it starts counts as asked by claude"""
    os.makedirs(WEB, exist_ok=True)
    c = WEB + '/fakeclaude.%d.c' % threading.get_ident()
    open(c, 'w').write(FAKE)
    subprocess.run(['musl-gcc', '-static', '-no-pie', '-Os', '-s', c, '-o', c[:-2]], check=True)
    os.replace(c[:-2], WEB + '/fakeclaude')
    os.unlink(c)
    h.sh('wget -q -O /usr/bin/claude http://10.0.2.100:%d/swap/fakeclaude; chmod 755 /usr/bin/claude; ls -l /usr/bin/claude' % PORT, 30)


def rules(t):
    """hold and release, a kernel that failed is not tried again, two failures stop it, the list tells it"""
    h = Hot(t)
    m = t.m
    if 'does not want' not in h.sh('kwork swap hold working on photos for 3h'):
        raise Bad('hold said nothing')
    out = h.sh('kos swap kernel self', 30)
    if 'not swapped' not in out or 'working on photos' not in out or 'until' not in out:
        raise Bad('a held swap was not refused with the reason: ' + out[:200])
    h.sh('kwork swap release')
    if 'allowed' in h.sh('kwork swap release'):
        raise Bad('released twice')
    for i in range(2):
        mark, t0 = h.go('self', 'panic0 a test change number %d' % (i + 1))
        m.expect(BACK, 40, 'did not come back', after=mark)
        m.expect(r'\[swap\] the session is back', 30, after=mark)
        time.sleep(1)
        h.shell()
    said = h.sh('kos swap kernel list')
    if len(re.findall(r'came back: a test change number \d\. kernel panic', said)) != 2:
        raise Bad('the list does not tell it: ' + said[:300])
    fake_claude(h)
    h.sh('kos set set workshop.swap_ask 0')
    out = h.sh('/usr/bin/claude kos swap kernel self', 30)
    if 'last two swaps failed' not in out:
        raise Bad('a third one was not stopped: ' + out[:200])
    if 'forgiven' not in h.sh('kwork swap release'):
        raise Bad('release did not start the count again')
    out = h.sh('/usr/bin/claude kos swap kernel self', 30)
    if 'has not run in the test window' not in out:
        raise Bad('an untried kernel was not refused: ' + out[:200])
    m.type('kos app launch workshop\n', 0.01)
    time.sleep(3)
    m.snap('workshop')
    if os.environ.get('HOT_PICTURES'):
        import shutil
        shutil.copyfile(m.d + '/workshop.png', os.environ['HOT_PICTURES'] + '/hotswap-list.png')


def alone(t):
    """nobody is asked: the kernel runs in the test window first, then it waits for a quiet minute and goes"""
    h = Hot(t)
    m = t.m
    fake_claude(h)
    h.sh('kos set set workshop.swap_ask 0; rm -rf /opt/claude; wget -q -O /home/user/k.elf ' + changed_kernel(), 120)
    mark = m.mark()
    put('g.cmd', b'kurono.autologin=1 kurono.boot.nodecide=1 kurono.x2apictest=2\n')
    put('g.disk', b'KURONO.KFS zero:32\nKURONO.LOG zero:8\n* root:\n')
    h.sh('for f in g.cmd g.disk; do wget -q -O /home/user/\\$f http://10.0.2.100:%d/swap/\\$f; done; cat /home/user/g.disk' % PORT, 30)
    out = h.sh('kcmd vm work start /home/user/k.elf ram=768 cpus=2 disk=/home/user/g.disk cmd=/home/user/g.cmd', 90)
    if 'started' not in out:
        raise NotRun('no test guest in here: ' + out[:200])
    m.expect(r"the guest's desktop is up", 120, 'the test guest has no desktop', after=mark)
    time.sleep(24)
    h.sh('kcmd vm work stop', 30)
    mark = m.mark()
    out = h.sh('/usr/bin/claude kos swap kernel /home/user/k.elf the clock shows seconds', 60)
    if 'it waits: somebody is at the PC' not in out:
        raise Bad('it did not wait for a quiet minute: ' + out[:300])
    t0 = time.time()
    m.expect(r'\[hot\] leaving for', 90, 'it never went', after=mark)
    t.note += ' waited %.0f s;' % (time.time() - t0)
    m.expect(KEPT, 40, 'not proved', after=mark)
    m.expect(r'\[swap\] the session is back', 30, after=mark)
    time.sleep(1)
    h.shell()
    said = h.sh('kos swap kernel list')
    if not re.search(r'in use after \d+\.\d s: the clock shows seconds', said):
        raise Bad('the list does not tell it: ' + said[:300])


def locked(t):
    """a locked screen is locked after the swap too, and the session is behind it"""
    h = Hot(t)
    m = t.m
    mark = m.mark()
    m.type('echo before-the-lock; (sleep 6; kos swap kernel self) &\n', 0.008)
    time.sleep(1)
    m.key('meta_l', 'l')
    m.expect(r'\[lock\] lock screen up', 5, 'it did not lock', after=mark)
    m.expect(KEPT, 60, 'no swap behind the lock', after=mark)
    m.expect(r'\[swap\] the session is back', 30, 'the session did not come back', after=mark)
    text = m.text()[mark:]
    if text.count('[lock] lock screen up') != 2 or '[lock] signed in' in text:
        raise Bad('the new kernel did not lock the screen again')
    time.sleep(1.5)
    m.snap('locked')
    m.click(640, 400)
    time.sleep(1.5)
    m.type('user\n', 0.03)
    m.expect(r'\[lock\] signed in', 10, 'the password was not taken', after=mark)
    time.sleep(2)
    if m.text()[mark:].find('[hot] desktop') < m.text()[mark:].rfind('[lock] lock screen up'):
        raise Bad('the desktop was shown before the lock')
    h.shell()


def dark(t):
    """a dark screen: the swap goes on, and it is dark again afterwards"""
    h = Hot(t)
    m = t.m
    h.sh('kos set set power.off_ac 1')
    mark = m.mark()
    m.type('(sleep 80; kos swap kernel self) &\n', 0.008)
    m.expect(r'\[screen\] off', 75, 'the screen did not go off', after=mark)
    m.expect(KEPT, 60, 'no swap in the dark', after=mark)
    k = m.mark()
    m.expect(r'\[swap\] the session is back', 30, 'the session did not come back', after=mark)
    m.expect(r'\[screen\] off: it was off before', 15, 'the light stayed on', after=mark)
    time.sleep(1)
    m.key('shift')
    m.expect(r'\[screen\] on', 10, 'it does not wake', after=mark + 1)
    time.sleep(2)
    h.shell()


def e2fsck(m):
    """the ext4 home of a stopped machine, checked read only on this PC"""
    if m.p.poll() is None:
        m.cmd('stop')
        m.kill()
    with klib.lock('e2fsck'):
        for i in range(12, 16):
            if not os.path.exists('/sys/block/nbd%d/pid' % i):
                break
        dev = '/dev/nbd%d' % i
        sh('modprobe nbd max_part=8', ok=True)
        # an overlay on top, so that the check may replay the journal without touching the disk
        o = m.d + '/fsck.qcow2'
        klib.overlay(o, m.disk)
        sh('qemu-nbd -f qcow2 --cache=unsafe -c %s %s' % (dev, o))
        try:
            for _ in range(100):
                if os.path.exists(dev + 'p7'):
                    break
                sh('partprobe ' + dev, ok=True)
                time.sleep(0.05)
            r = subprocess.run(['e2fsck', '-f', '-p', dev + 'p7'], capture_output=True, text=True)
            n = subprocess.run(['e2fsck', '-f', '-n', dev + 'p7'], capture_output=True, text=True)
        finally:
            sh('qemu-nbd -d ' + dev, ok=True)
            time.sleep(0.3)
            os.unlink(o)
    # 1: the journal was replayed or something small repaired on the way. the second look must be clean
    return r.returncode, n.returncode, (r.stdout + n.stdout)[-400:]


def power(t, commit=False):
    """the power goes at some moment of the swap: the old kernel starts, files are whole"""
    import random
    h = Hot(t)
    h.sh('mkdir -p /home/user/w; i=0; while [ \\$i -lt 200 ]; do echo \\$i \\$i \\$i > /home/user/w/f\\$i; i=\\$((i+1)); done; sync', 60)
    a = h.sums()
    wait = float(os.environ.get('HOT_CUT', random.uniform(0.2, 9)))
    m = t.m
    m.type('kos swap kernel self\n', 0.004)
    if commit:
        m.expect(r'\[hot\] proved, the disk gets', 40, 'never proved')
        time.sleep(random.uniform(0, 0.06))
    else:
        time.sleep(wait)
    last = ([l for l in m.text().split('\n') if '[hot]' in l or '[keeper]' in l] or ['before the jump'])[-1]
    m.kill()
    t.note += ' cut after %.1f s (%s);' % (wait, last.strip()[-60:])
    if t.state and 'hotext4' in t.state:
        r, n, text = e2fsck(m)
        t.note += ' e2fsck %d then %d;' % (r, n)
        if r > 1 or n:
            raise Bad('the file system is damaged: ' + text)
    h.m = t.cold()
    h.m.expect(r'\[hot\] desktop|ring-3 terminal start|\[GUIProcess\] online', 90, 'no desktop')
    if h.m.wait(r'\[swap\] the session is back', 12) is None:
        h.m.wait(r'ring-3 terminal start', 20)
    time.sleep(3)
    h.shell()
    a = h.sums()
    if a:
        raise Bad('files changed: ' + a[:300])


def commit(t):
    """the power goes while the held back writes reach the disk"""
    power(t, True)


def ext4_bad(t):
    """an ext4 home: a crash on trial leaves it as it was, clean"""
    h = Hot(t)
    if 'mounted /home from the data volume' not in open(t.state + '/boot.log', errors='replace').read():
        raise NotRun('the home is not on ext4 here')
    h.sh('echo hello > /home/user/hot.txt; sync')
    a = h.sums()
    for brk in ('panic0', 'gui', 'cliall'):
        mark, t0 = h.go('self', brk)
        t.m.expect(BACK, 60, 'the old kernel did not come back from ' + brk, after=mark)
        t.m.expect(r'\[swap\] the session is back', 30, after=mark)
        time.sleep(1)
        h.shell()
        a = h.sums()
        if a:
            raise Bad('files changed after %s: %s' % (brk, a[:300]))
    h.sh('sync')
    time.sleep(1)
    r, n, text = e2fsck(t.m)
    t.note += ' e2fsck %d then %d;' % (r, n)
    if r > 1 or n:
        raise Bad('the file system is damaged: ' + text)


def waitrestart(t):
    """a nobody-asked swap that only waits does not turn a Restart of the PC into itself"""
    h = Hot(t)
    m = t.m
    mark, t0 = h.go()                     # one normal swap, so "back" is a kernel that exists
    m.expect(KEPT, 45, 'the first swap was not proved', after=mark)
    m.expect(r'\[swap\] the session is back', 30, 'the windows did not come back', after=mark)
    time.sleep(1)
    h.shell()
    fake_claude(h)
    h.sh('kos set set workshop.swap_ask 0')
    out = h.sh('/usr/bin/claude kos swap kernel back waiting while someone is at the pc', 30)
    if 'it waits' not in out:
        raise Bad('the swap did not wait for a quiet moment: ' + out[:200])
    time.sleep(0.5)
    mark = m.mark()
    m.type('reboot\n', 0.008)
    t0 = time.time()
    while time.time() - t0 < 25 and m.p.poll() is None:
        time.sleep(0.2)
    txt = m.text()[mark:]
    if m.p.poll() is None:
        raise Bad('Restart did not restart the PC; the waiting swap went on' + (' (leaving for)' if '[hot] leaving for' in txt else ''))
    if '[hot] leaving for' in txt and '[power] resetting the machine' not in txt:
        raise Bad('Restart became a kernel swap')
    h.m = m = t.cold()
    m.expect(r'ring-3 terminal start', 90, 'no terminal after the restart')
    time.sleep(3)
    h.shell()
    said = h.sh('kos swap kernel list')
    if 'came back' in said or 'old kernel is back' in m.text():
        raise Bad('a waiting swap ended by Restart was reported as failed: ' + said[:300])


def calloff(t):
    """a swap that cannot go on and ends in a normal restart is not reported as a swap that died"""
    h = Hot(t)
    m = t.m
    mark = m.mark()
    m.type('kos swap kernel self gofail\n', 0.004)
    m.expect(r'\[power\] resetting the machine', 30, 'the PC did not restart after the swap could not go', after=mark)
    t0 = time.time()
    while time.time() - t0 < 10 and m.p.poll() is None:
        time.sleep(0.2)
    if m.p.poll() is None:
        raise Bad('the normal restart did not happen')
    h.m = m = t.cold()
    m.expect(r'ring-3 terminal start', 90, 'no terminal after the restart')
    time.sleep(3)
    h.shell()
    said = h.sh('head -5 /home/user/.kurono/hotswap/last.txt')
    if 'old kernel is back' in said or 'result=started' in said or 'restarted in the middle' in said:
        raise Bad('a swap called off was reported as failed: ' + said[:300])
    if 'BACK after a restart' in m.text():
        raise Bad('the cold start took it for a swap that died')
    lst = h.sh('kos swap kernel list')
    if 'came back' in lst:
        raise Bad('it was listed as failed: ' + lst[:300])


TESTS = {'hot_locked': locked, 'hot_dark': dark, 'hot_rules': rules, 'hot_alone': alone, 'hot_file': from_file, 'hot_session': session, 'hot_unsaved': unsaved, 'hot_power': power, 'hot_commit': commit, 'hot_one': one, 'hot_twenty': twenty, 'hot_files': files, 'hot_waitrestart': waitrestart, 'hot_calloff': calloff}
BUDGET = {'hot_locked': 60, 'hot_dark': 150, 'hot_rules': 120, 'hot_alone': 200, 'hot_commit': 90, 'hot_unsaved': 60, 'hot_file': 90, 'hot_session': 60, 'hot_power': 90, 'hot_one': 40, 'hot_twenty': 400, 'hot_files': 80, 'hot_waitrestart': 140, 'hot_calloff': 90}
for _n in BAD:
    TESTS['hot_' + _n] = bad(_n)
    BUDGET['hot_' + _n] = 60
for _n in RESET:
    TESTS['hot_' + _n] = reset(_n)
    BUDGET['hot_' + _n] = 90
