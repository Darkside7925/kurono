# kmachine.py: klib's Machine when ktest runs inside Kurono. the guest is the workshop's (src/virt/workguest.h),
# reached through /dev/kshell; a test sees the same object it gets with QEMU.
import os, re, time, struct, zlib, subprocess
import klib
from klib import Bad, NotRun

K = '/home/user/.kurono/work'
LOG = '/home/user/vmshare/kguest.log'
TMP = '/system/tmp/.kwork-py'      # what a program calls /tmp is /system/tmp to the kernel
W, H = 1280, 800
USAGE = {'ret': 40, 'esc': 41, 'backspace': 42, 'tab': 43, 'spc': 44, 'minus': 45, 'equal': 46, 'bracket_left': 47, 'bracket_right': 48,
         'backslash': 49, 'semicolon': 51, 'apostrophe': 52, 'grave_accent': 53, 'comma': 54, 'dot': 55, 'slash': 56, 'caps_lock': 57,
         'print': 70, 'scroll_lock': 71, 'pause': 72, 'insert': 73, 'home': 74, 'pgup': 75, 'delete': 76, 'end': 77, 'pgdn': 78,
         'right': 79, 'left': 80, 'down': 81, 'up': 82, 'num_lock': 83, 'ctrl': 224, 'ctrl_l': 224, 'shift': 225, 'shift_l': 225, 'alt': 226, 'alt_l': 226,
         'meta_l': 227, 'ctrl_r': 228, 'shift_r': 229, 'alt_r': 230, 'meta_r': 231, '0': 39}
USAGE.update({chr(97 + i): 4 + i for i in range(26)})
USAGE.update({str(i): 29 + i for i in range(1, 10)})
USAGE.update({'f%d' % i: 57 + i for i in range(1, 13)})


def shell(line):
    """one kernel shell command: its text and its status"""
    r = subprocess.run(['kcmd', '-c', line], capture_output=True, text=True, errors='replace')
    return r.stdout.replace('\r', ''), r.returncode


class StoppedByOwner(BaseException):
    pass


def work(line):
    out, rc = shell('vm work ' + line)
    if rc == 130:
        raise StoppedByOwner()
    return out, rc


def state():
    return dict(l.split('=', 1) for l in work('state')[0].split('\n') if '=' in l)


class Proc:
    """what the tests ask of the qemu process"""
    def __init__(self, m):
        self.m = m

    def poll(self):
        s = state().get('state')
        return None if s in ('running', 'starting') else 1

    def kill(self):
        self.m.kill()

    def wait(self, t=0):
        return 0


class Guest(klib.Machine):
    def __init__(self, d):
        os.makedirs(d, exist_ok=True)
        os.makedirs(TMP, exist_ok=True)
        self.d, self.log, self.res, self.err = d, LOG, (W, H), d + '/none'
        self.p, self.n, self.sent = Proc(self), 0, 0
        self.last_poll = 0
        for name in ('serial.log',):
            p = d + '/' + name
            if os.path.lexists(p):
                os.unlink(p)
            os.symlink(LOG, p)

    def events(self, text, t=30):
        p = TMP + '/ev'
        open(p, 'w').write(text)
        out, rc = work('do 3 0 in=%s t=%d' % (p, t))
        if rc:
            raise Bad('the guest does not take input: ' + out.strip())

    # the calls the tests make on qemu directly: input events only
    def cmd(self, name, args=None, timeout=20):
        if name != 'input-send-event':
            raise NotRun('this test talks to qemu itself (%s)' % name)
        out = []
        for e in args['events']:
            d = e['data']
            if e['type'] == 'key':
                u = USAGE.get(d['key']['data'])
                if not u:
                    raise NotRun('no key ' + d['key']['data'])
                out.append('k %d %d' % (u, d['down']))
            elif e['type'] == 'btn':
                b = d['button']
                if b.startswith('wheel'):
                    if d['down']:
                        out.append('w %d' % (-1 if b == 'wheel-down' else 1))
                else:
                    out.append('b %s %d' % (b[0], d['down']))
            elif e['type'] == 'abs':
                if d['axis'] == 'x':
                    self.ax = d['value'] * W // 32767
                else:
                    out.append('m %d %d' % (self.ax, d['value'] * H // 32767))
        if out:
            self.events('\n'.join(out) + '\n')

    def key(self, *ks, hold=0.012):
        us = [USAGE[k] for k in ks]
        self.events(''.join('k %d 1\n' % u for u in us) + 's %d\n' % (hold * 1000) + ''.join('k %d 0\n' % u for u in reversed(us)) + 's %d\n' % (hold * 1000))

    def type(self, text, gap=0.012):
        # there is no network in this guest. admin_flag waited for a program it could not fetch,
        # and futex_load ran an endless loop of a program that was not there. Both were reported
        # as kernel failures, but they were failures of the test.
        if '10.0.2.100' in text:
            raise NotRun('fetches a program over the test network, which this guest has not')
        ev = []
        g = 's %d' % (gap * 1000)
        for ch in text:
            shift = False
            if ch in klib.KEYS:
                k = klib.KEYS[ch]
            elif ch in klib.SHIFTED:
                k, shift = klib.SHIFTED[ch], True
            elif ch.isupper():
                k, shift = ch.lower(), True
            else:
                k = ch
            u = USAGE[k]
            ev += (['k 225 1'] if shift else []) + ['k %d 1' % u, g, 'k %d 0' % u] + (['k 225 0'] if shift else []) + [g]
            if len(ev) > 1500:
                self.events('\n'.join(ev) + '\n', 60)
                ev = []
        if ev:
            self.events('\n'.join(ev) + '\n', 60)

    def move(self, x, y):
        self.events('m %d %d\n' % (x, y))

    def click(self, x, y, n=1):
        self.events('m %d %d\ns 60\n' % (x, y) + 'b l 1\ns 40\nb l 0\ns 40\n' * n)

    def scroll(self, down=True, n=1):
        self.events('w %d\n' % (-n if down else n))

    # the log of the guest is a file that grows; read only what is new
    def text(self):
        try:
            sz = os.path.getsize(LOG)
        except OSError:
            return ''
        if sz < self.sent:
            self.sent, self.buf = 0, ''
        if sz > self.sent:
            with open(LOG, 'rb') as f:
                f.seek(self.sent)
                b = f.read()
            self.sent += len(b)
            self.buf = getattr(self, 'buf', '') + b.decode('utf-8', 'replace').replace('\r', '')
        return getattr(self, 'buf', '')

    def wait(self, rx, t=5.0, after=0):
        # slow machines get more time for the same wait. The factor is KWORK_SLOW,
        # worked out at the start.
        end = time.time() + (t if rx == r'never' else t * SLOW)
        c = re.compile(rx)
        while True:
            m = c.search(self.text()[after:])
            if m:
                return m
            now = time.time()
            if now > end:
                return None
            if now - self.last_poll > 2:
                self.last_poll = now
                if self.p.poll() is not None:
                    return None
            time.sleep(0.03)

    def pixels(self, x0, y0, x1, y1, step):
        p = TMP + '/px'
        out, rc = work('pixels %d %d %d %d %d %s' % (x0, y0, x1 - x0, y1 - y0, step, p))
        if rc:
            raise Bad('no picture from the guest: ' + out.strip())
        return open(p, 'rb').read()

    def screen(self):
        return W, H, self.pixels(0, 0, W, H, 1)

    def region(self, x0, y0, x1, y1):
        return self.pixels(x0, y0, x1, y1, 2)

    def changed(self, box, before, t=3.0, share=0.02):
        return klib.Machine.changed(self, box, before, t * SLOW, share)

    def snap(self, name='screen'):
        p = '%s/%s.png' % (self.d, name)
        shell('vm work snap ' + p)
        return p

    def kill(self):
        work('stop')


SLOW = 1.0


def set_slow(v):
    global SLOW
    SLOW = v


def start(tree, flags, fresh=True, cpus=2):
    """the workshop's guest with this state's flags; seconds it took"""
    t0 = time.time()
    if fresh:
        r = subprocess.run([os.environ['KWORK'], 'start', '--cpus', str(cpus), '--flags', flags, tree], capture_output=True, text=True, errors='replace',
                           env=dict(os.environ, KWORK_QUIET='1'))
        if r.returncode == 130:
            raise StoppedByOwner()
        if r.returncode:
            raise NotRun('the guest did not start: ' + (r.stdout + r.stderr).strip()[-600:])
        return time.time() - t0
    out, rc = work('start %s/build/kurono_base.elf disk=keep cmd=%s/cmd cpus=%d ram=1024' % (tree, K, cpus))
    if rc:
        raise NotRun('no second start: ' + out)
    return time.time() - t0


def cold(m):
    """hard power off, then a start from the same disk"""
    work('stop keep')
    start(os.environ['KWORK_TREE'], '', fresh=False)
    n = Guest(m.d)
    n.sent = 0
    end = time.time() + 240
    while state().get('up') != '2':
        if time.time() > end or n.p.poll() is not None:
            raise Bad('it does not start again from its disk')
        time.sleep(0.5)
    return n
