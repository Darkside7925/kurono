#!/usr/bin/env python3
# soak.py: hours of use packed into minutes. everything a person does, back to back, in an order made from a seed that is
# printed; the guest's own checks (data/soakw.c) and the log are read all the time. see README.md, "The soak".
import os, sys, re, json, time, random, shutil, argparse, threading, functools, collections, subprocess
HERE = os.path.dirname(os.path.realpath(__file__))
sys.path.insert(0, HERE)
sys.dont_write_bytecode = True
from http.server import ThreadingHTTPServer, SimpleHTTPRequestHandler
import klib
from klib import Bad, NotRun

NORMAL = {'program starts': 3300, 'forks': 3220, 'claude starts': 155, 'windows': 23, 'store saves': 310, 'restarts': 0.5, 'kernel swaps': 0.5}
# lines that are never right. the second word says whose list it is on; '' is nobody's yet
WRONG = [
    (r'KERNEL PANIC|PANIC!|KeBugCheck', 'fatal'),
    (r'\[runbits\] REPAIRED', 'w-bugs'), (r'\[usrflt\]|\[ffault\]|RUST PANIC', ''),
    (r'\[mmlk\][^\n]*(BUG|LOST|SWAP|refused)', ''), (r'refused the free of a reserved', ''), (r'\[pmm\] refused', ''), (r'\[pmm\][^\n]*(double|twice|bad free)', ''),
    (r'soakw FAIL|soakw STILL|soakw \w+ BAD', ''), (r'\[watchdog\] graphics loop hung', ''), (r'batch reap TIMEOUT|\[NVMe\][^\n]*(timeout|TIMEOUT)', ''),
    (r'leaked=[1-9]', ''), (r'region table full', ''), (r'\[heap\][^\n]*(corrupt|BAD)|Heap: [^\n]*(corrupt|double)', ''),
    (r'lockcheck\][^\n]*(inversion|order|held)', ''), (r'\[persist\][^\n]*(FAIL|failed|error)', 'move-retry'), (r'\[hot\] BACK', 'w-hot'),
]
STALL = re.compile(r'\[stall\] cpu(\d+) \S+ (\d+) ms by (\S+)[^\n]*')


class Line:
    """lines for the guest's shell, over one http answer that never ends (soakw ctl). it needs no window in front and
    comes back by itself after a cut network"""
    def __init__(self, port):
        self.lines, self.cv, self.nr = [], threading.Condition(), 0
        me = self

        class H(SimpleHTTPRequestHandler):
            def log_message(self, *a):
                pass

            def do_GET(self):
                if not self.path.startswith('/ctl'):
                    return SimpleHTTPRequestHandler.do_GET(self)
                seen = int(self.path.split('from=')[-1] or 0)
                self.send_response(200)
                self.end_headers()
                try:
                    while True:
                        with me.cv:
                            me.cv.wait_for(lambda: me.lines and me.lines[-1][0] > seen, 5)
                            new = [x for x in me.lines if x[0] > seen]
                        self.wfile.write(''.join('%d %s\n' % x for x in new).encode() or b'\n')
                        self.wfile.flush()
                        seen = new[-1][0] if new else seen
                except OSError:
                    pass
        ThreadingHTTPServer.allow_reuse_address = True
        self.srv = ThreadingHTTPServer(('127.0.0.1', port), functools.partial(H, directory=HERE + '/web'))
        self.srv.daemon_threads = True
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()

    def put(self, line):
        with self.cv:
            self.nr += 1
            self.lines = self.lines[-50:] + [(self.nr, line)]
            self.cv.notify_all()
            return self.nr

    def reset(self):
        """a guest that started anew must not get the old lines again"""
        with self.cv:
            self.lines = []


class Machine(klib.Machine):
    """the log of an hour is long: only its last part is kept in memory, places in it are counted from its start"""
    KEEP = 6 << 20

    def __init__(self, *a, **k):
        self.buf, self.base, self.fh, self.lk = '', 0, None, threading.RLock()
        super().__init__(*a, **k)

    def pull(self):
        with self.lk:
            if not self.fh:
                try:
                    self.fh = open(self.log, 'rb')
                except OSError:
                    return
            new = self.fh.read()
            if new:
                self.buf += new.decode('latin-1').replace('\r', '')
                if len(self.buf) > 2 * self.KEEP:
                    cut = len(self.buf) - self.KEEP
                    self.buf, self.base = self.buf[cut:], self.base + cut

    def since(self, mark):
        with self.lk:
            self.pull()
            return self.buf[max(0, mark - self.base):]

    def text(self):
        return self.since(0)

    def mark(self):
        with self.lk:
            self.pull()
            return self.base + len(self.buf)

    def wait(self, rx, t=5.0, after=0):
        end = time.time() + t
        while True:
            m = re.search(rx, self.since(after))
            if m:
                return m
            if time.time() > end or self.p.poll() is not None:
                return None
            time.sleep(0.02)


class Shuffle(threading.Thread):
    """the pc takes cpus away from the machine at the worst moments: for some ms several of its cpus share one of the
    pc's, so one stands still in the middle of anything while another runs. works on any kernel"""
    def __init__(self, m, seed):
        super().__init__(daemon=True)
        self.m, self.r, self.on = m, random.Random(seed), True
        self.start()

    def run(self):
        all_ = set(range(os.cpu_count()))
        try:
            tids = [c['thread-id'] for c in self.m.cmd_fast()]
            while self.on and self.m.p.poll() is None:
                home = self.r.sample(sorted(all_), max(1, len(tids) // self.r.choice((2, 3, 4))))
                for t in tids:
                    os.sched_setaffinity(t, {self.r.choice(home)} if self.r.random() < 0.8 else all_)
                time.sleep(self.r.choice((0.01, 0.03, 0.08)))
                if self.r.random() < 0.3:
                    for t in tids:
                        os.sched_setaffinity(t, all_)
                    time.sleep(self.r.random() * 0.3)
        except (OSError, NotRun, Bad):
            pass


class Dead(Exception):
    """the machine is gone or stands still: this part of the run is over"""


class Soak:
    def __init__(self, a, tree):
        self.a, self.tree, self.r = a, tree, random.Random(a.seed)
        self.d = '%s/%d-soak-%d' % (klib.RUNS, os.getpid(), a.seed)
        os.makedirs(self.d, exist_ok=True)
        self.out = '%s/soak-%s-%d' % (klib.FAST, time.strftime('%m%d-%H%M%S'), a.seed)
        os.makedirs(self.out, exist_ok=True)
        self.logf = open(self.out + '/actions.txt', 'w')
        self.counts, self.found, self.recent = collections.Counter(), {}, collections.deque(maxlen=12)
        self.T0, self.seen, self.m, self.boot_nr, self.tok, self.stats, self.acts = time.time(), 0, None, 0, 0, [], 0
        self.vm_s, self.lat, self.wmark = 0.0, [], 0
        self.devkit_src = getattr(a, 'devkit', '') or os.environ.get('KTEST_DEVKIT', '')
        if not self.devkit_src:
            for cand in (tree + '/devkit/DEVKIT.TAR', tree + '/build/pack/DEVKIT.TAR'):
                if os.path.exists(cand):
                    self.devkit_src = cand
                    break
        self.devkit_boot = 0
        self.line = Line(klib.WEB)

    def say(self, *x):
        s = '%7.1f %s' % (time.time() - self.T0, ' '.join(map(str, x)))
        print(s, flush=True)
        self.logf.write(s + '\n')
        self.logf.flush()

    # ---- the machine
    def disk(self):
        sig = klib.build_signature(self.tree)
        klib.use(sig)
        klib.housekeeping(sig)
        base = klib.roomy_disk(self.tree, sig) if self.a.ff else klib.prepared_disk(self.tree, sig)
        self.qc = self.d + '/disk.qcow2'
        klib.overlay(self.qc, base)
        flags = 'kurono.ken.enforce=0 kurono.kui.open=terminal kurono.hot.test=1 kurono.hot.test.wait=5 ' + ('kurono.fftrace=1 ' if self.a.ff else '') + self.a.flags
        with klib.fatmount(self.qc) as mnt:
            klib.put_flags(mnt, self.tree, flags, self.d)
            if os.path.exists(mnt + '/FILLER.BIN'):
                os.unlink(mnt + '/FILLER.BIN')
            if self.a.ext4:
                shutil.copyfile(HERE + '/data/datafs_p7.cfg', mnt + '/DATAFS.CFG')
            os.makedirs(mnt + '/MEDIA', exist_ok=True)
            for i in (1, 2, 3):
                shutil.copyfile(klib.FAST.rsplit('/', 1)[0] + '/fast/media/a5_song.mp3', mnt + '/MEDIA/a%d.mp3' % i)
            if self.a.alpine:
                for n in ('ALPINIT.BIN', 'ALPKERN.BIN'):
                    shutil.copyfile(self.a.alpine + '/' + n, mnt + '/' + n)
                sparse_into(self.a.alpine + '/ALPINE.IMG', mnt + '/ALPINE.IMG')
            if self.devkit_src and os.path.exists(self.devkit_src):
                dst = mnt + '/DEVKIT.TAR'
                if not os.path.exists(dst) or os.path.getsize(dst) != os.path.getsize(self.devkit_src):
                    shutil.copyfile(self.devkit_src, dst)
        self.vf = self.d + '/vars'
        shutil.copyfile(klib.GOLD + '/laptop.vars', self.vf)

    def boot(self):
        self.boot_nr += 1
        self.line.reset()
        klib.path5(self.vf)
        d = '%s/b%d' % (self.d, self.boot_nr)
        self.m = Machine(d, self.qc, self.vf, self.d + '/ram', share=True, audio='wav,id=a0,path=%s/sound.wav' % d if self.a.wav else None)
        self.m.cmd_fast = lambda: self.cpus
        self.seen, self.b0 = 0, time.time()
        klib.boot_menu(self.m)
        self.cpus = self.m.cmd('query-cpus-fast')
        if self.m.wait(r'\[GUIProcess\] online', 150) is None:
            self.dead('the desktop did not come up')
        if self.m.wait(r'ring-3 terminal start', 60) is None:
            self.dead('no terminal after the start')
        self.counts['restarts'] += 1
        self.connect(True)
        self.shuffle = Shuffle(self.m, self.a.seed) if self.a.shuffle else None

    def connect(self, fresh=False):
        m = self.m
        for i in range(6):
            time.sleep(1.5)
            m.type('cd /tmp; curl -so soakw http://10.0.2.100:%d/soakw; chmod +x soakw; ./soakw ctl 10.0.2.100 %d; cd; clear\n' % (klib.WEB, klib.WEB), 0.006)
            if self.sh('echo hello', 10, must=False) is not None:
                self.sh('mkdir -p /home/user/soak; cd /home/user; git config --global user.email a@b; git config --global user.name a; rm -f /tmp/soak.agents /tmp/soak.hog /tmp/soak.spawn', 20)
                return
        self.dead('the line into the guest does not come up')

    def bg(self, cmd):
        return self.line.put(cmd)

    def sh(self, cmd, timeout=40, must=True):
        """run a line, give back its output"""
        mark = self.m.mark()
        n = self.line.nr + 1
        self.line.put('(%s) 2>&1 | /tmp/soakw log %d' % (cmd, n))
        r = self.m.wait(r'@%d-end' % n, timeout, mark)
        self.look()
        if not r:
            if self.m.p.poll() is not None:
                self.dead('the machine is gone')
            if must:
                raise Bad('no end after %d s of: %s' % (timeout, cmd[:120]))
            return None
        return '\n'.join(re.findall(r'@%d@([^\n]*)' % n, self.m.since(mark)))

    # ---- what is wrong
    def find(self, sig, text, owner=''):
        key = re.sub(r'0x[0-9A-Fa-f]+|\d+', '#', sig)[:110]
        f = self.found.get(key)
        if f:
            f['n'] += 1
            return
        self.found[key] = dict(n=1, at=round(time.time() - self.T0, 1), act=self.acts, text=text[:400], owner=owner, after=list(self.recent), boot=self.boot_nr)
        self.say('FOUND', owner and '(%s)' % owner, text[:300])
        try:
            self.m.snap('found')
            shutil.copyfile(self.m.d + '/found.png', '%s/found%d.png' % (self.out, len(self.found)))
            self.keep_log(4 << 20)
        except Exception:
            pass

    def keep_log(self, tail=None):
        b = open(self.m.log, 'rb')
        if tail:
            b.seek(max(0, os.path.getsize(self.m.log) - tail))
        open('%s/serial-b%d.log' % (self.out, self.boot_nr), 'wb').write(b.read())

    def look(self):
        """everything new in the log since the last look"""
        end = self.m.mark()
        new = self.m.since(self.seen)
        cut = new.rfind('\n') + 1
        new = new[:cut]
        self.seen = end - (len(self.m.since(self.seen)) - cut) if cut else self.seen
        if not new:
            return
        c = self.counts
        c['program starts'] += new.count('Created process:')
        c['forks'] += new.count('[fork] pid=')
        c['claude starts'] += len(re.findall(r'Created process: \S*claude', new)) + len(re.findall(r'soakw agent \w+ seed', new))
        c['windows'] += len(re.findall(r'\[wl\] window \d+', new))
        c['store saves'] += new.count('[persist] saved')
        c['kernel swaps'] += new.count('[hot] KEPT')
        for rx, owner in WRONG:
            for l in re.findall(r'[^\n]*(?:%s)[^\n]*' % rx, new):
                l = l if isinstance(l, str) else l[0]
        for l in new.split('\n'):
            if '@@' in l[:40]:
                continue
            if 'RAWEXC' in l:
                m = re.search(r'rip=0x([0-9A-Fa-f]+)', l)
                kernel = not m or int(m.group(1), 16) >= 0x800000000000
                if kernel:
                    self.find(l, l)
                    time.sleep(3)
                    self.dead('panic: ' + l[:200])
                continue
            for rx, owner in WRONG:
                if re.search(rx, l):
                    if owner == 'fatal':
                        self.find(l, l)
                        time.sleep(3)
                        self.dead('panic: ' + l[:200])
                    self.find(re.sub(r'^\[\d+\]', '', l), l, owner)
                    break
        for cpu, ms, who in STALL.findall(new):
            c['stalls'] += 1
            if int(ms) > self.a.stall:
                self.find('stall by ' + who, re.search(r'\[stall\] cpu%s \S+ %s ms by [^\n]*' % (cpu, ms), new).group(0))

    def dead(self, why):
        """keep all that tells why, and end this part"""
        self.say('DEAD', why)
        try:
            regs = []
            for i in range(6):
                regs.append(self.m.cmd('human-monitor-command', {'command-line': 'info registers -a'}, 10))
                time.sleep(0.15)
            open('%s/regs-b%d.txt' % (self.out, self.boot_nr), 'w').write('\n=====\n'.join(regs))
            self.m.snap('dead')
            shutil.copyfile(self.m.d + '/dead.png', '%s/dead-b%d.png' % (self.out, self.boot_nr))
        except Exception as e:
            self.say('(no registers: %s)' % str(e)[:100])
        self.keep_log()
        self.find('dead: ' + why, why)
        raise Dead(why)

    # ---- hands
    def token(self):
        self.tok += 1
        return 'tok%dx%d' % (self.a.seed, self.tok)

    def wins(self):
        out = self.sh('kos win list')
        return [dict(id=int(a), title=t.strip(), focus='yes' in f, x=int(x), y=int(y), w=int(w), h=int(h), min='min' in s) for a, s, f, x, y, w, h, t in
                re.findall(r'^\s*(\d+)\s+(\S+)(\s+(?:yes)?\s*)(-?\d+),(-?\d+)\s+(\d+)x(\d+)\s+(.*)$', out, re.M)]

    def btn(self, down, b='left'):
        self.m.cmd('input-send-event', {'events': [{'type': 'btn', 'data': {'button': b, 'down': down}}]})
        time.sleep(0.02)

    def drag(self, *pts):
        m = self.m
        m.move(*pts[0])
        time.sleep(0.05)
        self.btn(True)
        for a, b in zip(pts, pts[1:]):
            for i in range(1, 7):
                m.move(a[0] + (b[0] - a[0]) * i // 6, a[1] + (b[1] - a[1]) * i // 6)
                time.sleep(0.008)
            time.sleep(self.r.choice((0, 0.05, 0.3)))
        self.btn(False)

    def typed(self, secs=12):
        """what is typed must arrive, in the window in front, all of it"""
        m, k = self.m, self.token()
        mark, t0 = m.mark(), time.time()
        m.type(' echo %s > /dev/kmsg\n' % k, 0.005)
        if m.wait(r'\[kmsg\][^\n]*%s\b' % k, secs, mark):
            self.lat.append(time.time() - t0)
            return True
        self.look()
        if klib.dropped_keys(m):
            return True
        return False

    # ---- things a person does. each leaves the machine as it likes, no action needs another one
    def wait_gone(self, ids, secs=8):
        """keys are queued in the usb ring: an alt+f4 sent here must close THIS window before the next action opens
        another one, or it closed the next terminal and the typed line went into it (seen in seed 9)."""
        end = time.time() + secs
        while time.time() < end:
            if not [x for x in self.wins() if x['id'] in ids]:
                return
            time.sleep(0.15)

    def a_terminal(self):
        m = self.m
        old = {x['id'] for x in self.wins()}
        mark = m.mark()
        if self.r.random() < 0.5:
            m.key('meta_l', 'd', hold=0.03)
            time.sleep(0.25)
            m.click(51, 85, 2)
            if not m.wait(r'ring-3 terminal start', 5, mark):
                self.counts['icon not taken'] += 1
                self.sh('kos term new')
        else:
            self.sh('kos term new')
        if not m.wait(r'\[wl\] window \d+', 15, mark):
            raise Bad('a new terminal shows no window in 15 s')
        time.sleep(0.6)
        mine = set()
        for _ in range(20):
            mine = {x['id'] for x in self.wins() if x['id'] not in old}
            if mine:
                break
            time.sleep(0.1)
        for i in range(self.r.randint(1, 3)):
            if not self.typed():
                self.sh('kos win list')
                raise Bad('typed text did not arrive in the new terminal')
            m.type(self.r.choice(['ls -la /system/bin\n', 'ls -R /etc | tail -300\n', 'cat /proc/meminfo\n', 'seq 1 4000\n', 'git --version; tar --help\n', 'dmesg | tail -200\n']), 0.004)
        how = self.r.random()
        if how < 0.4:
            m.type('\nexit\n', 0.005)
        elif how < 0.7:
            m.key('alt', 'f4', hold=0.03)
        elif how < 0.85:
            m.type('while :; do echo y; done\n', 0.004)
            time.sleep(0.4)
            m.key('ctrl', 'c')
            if not self.typed():
                raise Bad('ctrl+c did not end a loop, or the shell is gone')
            m.key('ctrl', 'd')
        else:
            m.type('(sleep 100; true) &\n./nothing; sleep 50\n', 0.004)
            m.key('alt', 'f4', hold=0.03)
        self.wait_gone(mine)

    APPS = ['calculator', 'editor', 'files', 'settings', 'clock', 'mediaplayer', 'taskmanager', 'store', 'camera']

    def a_app(self):
        n = self.r.randint(1, 3)
        for a in self.r.sample(self.APPS, n):
            self.sh('kos app launch ' + a)
            self.counts['apps opened'] += 1
        time.sleep(self.r.choice((0.1, 0.8, 1.5)))
        w = [x for x in self.wins() if x['focus'] and not x['min']]
        if w:
            w = w[0]
            for i in range(self.r.randint(2, 10)):
                self.m.click(w['x'] + self.r.randint(8, max(9, w['w'] - 90)), min(790, w['y'] + self.r.randint(40, max(41, w['h'] - 10))))
                if self.r.random() < 0.3:
                    self.m.scroll(self.r.random() < 0.6, self.r.randint(1, 5))
                if self.r.random() < 0.3:
                    self.m.type(self.r.choice(['12+30\n', 'hello there', '\t\t ', '3*7=']), 0.004)
            self.m.key('esc')

    def a_close(self):
        w = self.wins()
        self.r.shuffle(w)
        for x in w[:self.r.randint(1, max(1, len(w)))]:
            self.bg('kos win close %d' % x['id'])
        time.sleep(0.3)

    def a_windows(self):
        m = self.m
        for i in range(self.r.randint(3, 8)):
            k = self.r.random()
            if k < 0.35:
                m.key('meta_l', self.r.choice(('left', 'right', 'up', 'down')), hold=0.015)
            elif k < 0.55:
                e = lambda k, d: m.cmd('input-send-event', {'events': [{'type': 'key', 'data': {'down': d, 'key': {'type': 'qcode', 'data': k}}}]})
                e('alt', True)
                for j in range(self.r.randint(1, 5)):
                    m.key('tab', hold=0.02)
                time.sleep(self.r.choice((0, 0.1, 0.4)))
                e('alt', False)
            elif k < 0.65:
                m.key('meta_l', 'd', hold=0.02)
            elif k < 0.72:
                m.key('meta_l', 'ctrl', self.r.choice(('left', 'right')), hold=0.02)
            elif k < 0.76:
                m.key('meta_l', hold=0.03)
                time.sleep(0.2)
                m.type(self.r.choice(['calc', 'set', 'xyz']), 0.01)
                m.key('esc')
                m.key('esc')
            elif k < 0.82:
                w = [x for x in self.wins() if not x['min']]
                if w:
                    m.key('meta_l', 'f', hold=0.025)
                    time.sleep(self.r.choice((0.1, 0.3, 0.6)))
                    if self.r.random() < 0.75:
                        m.key('meta_l', 'f', hold=0.025)
                self.counts['full screen'] += 1
            else:
                w = [x for x in self.wins() if not x['min'] and x['y'] >= 0]
                if w:
                    w = self.r.choice(w)
                    g = (max(110, min(1200, w['x'] + w['w'] // 2 - 60)), max(30, w['y'] + 12))
                    self.drag(g, (self.r.randint(0, 1279), self.r.randint(30, 780)), self.r.choice([(0, 400), (1279, 400), (640, 0), (0, 30), (500, 300), (700, 350)]))
            time.sleep(self.r.choice((0, 0.05, 0.3)))

    def a_clip(self):
        """text goes through the clipboard from one terminal to another, whole"""
        m = self.m
        n = self.r.choice((40, 2000, 60000))
        want = self.sh("(tr -dc a-zA-Z0-9 < /dev/urandom 2>/dev/null | head -c %d > /tmp/c1); (printf '\\033]52;c;'; base64 -w0 /tmp/c1; printf '\\007') > /tmp/c1.osc; sha1sum < /tmp/c1" % n)[:40]
        mark = m.mark()
        self.sh('kos term new')
        if not m.wait(r'\[wl\] window \d+', 15, mark):
            raise Bad('a new terminal shows no window in 15 s')
        time.sleep(0.6)
        if not self.typed():
            raise Bad('typed text did not arrive in the new terminal')
        mark = m.mark()
        m.type("printf '\\033[?2004l'; cat /tmp/c1.osc; stty -icanon -echo; echo c2go > /dev/kmsg; head -c %d > /tmp/c2; stty sane; echo c2done > /dev/kmsg\n" % n, 0.004)
        if not m.wait(r'\[kmsg\][^\n]*c2go', 20, mark):
            raise Bad('the shell did not get to the paste')
        time.sleep(0.8 + n / 60000)
        mark = m.mark()
        m.key('ctrl', 'shift', 'v')
        ok = m.wait(r'c2done', 15, mark)
        got = self.sh('sha1sum < /tmp/c2; wc -c < /tmp/c2')
        if not ok:
            m.key('ctrl', 'c')
        m.key('alt', 'f4', hold=0.03)
        if got[:40] != want:
            raise Bad('%d bytes through the clipboard came out as %r, wanted %s' % (n, got[:120], want))

    def a_claude(self):
        """claude code itself: starts back to back, and its first screen, closed in the middle"""
        if self.a.ff:
            return self.a_agent()
        k = self.r.random()
        if k < 0.7:
            n = self.r.randint(2, 6)
            out = self.sh('for i in %s; do claude --version; git --version; done' % ' '.join(map(str, range(n))), 60 * n)
            if out.count('Claude Code') != n:
                raise Bad('claude --version answered %d of %d times: %s' % (out.count('Claude Code'), n, out[:200]))
        else:
            mark = self.m.mark()
            self.sh('kos term new claude')
            self.m.wait(r'\[wl\] window \d+', 15, mark)
            time.sleep(self.r.random() * 12)
            if self.r.random() < 0.5:
                self.m.key('ctrl', 'c')
                self.m.key('ctrl', 'c')
            self.m.key('alt', 'f4', hold=0.03)

    def a_agent(self):
        for i in range(self.r.randint(1, 3)):
            self.bg('/tmp/soakw agent %d %d & echo $! >> /tmp/soak.agents' % (self.r.choice((10, 40, 120)), self.r.randint(1, 1 << 30)))
        if self.r.random() < 0.3:                      # killed in the middle, like a person who presses ctrl+c
            time.sleep(self.r.random() * 2)
            self.bg('for p in $(cat /tmp/soak.agents 2>/dev/null); do kill -9 $p 2>/dev/null; done; : > /tmp/soak.agents')

    def a_spawn(self):
        self.bg('/tmp/soakw spawn %d %d & echo $! >> /tmp/soak.spawn' % (self.r.choice((50, 200, 600)), self.r.randint(1, 1 << 30)))

    def a_files(self):
        k, s = self.r.randint(0, 5), self.r.randint(1, 1 << 30)
        d = '/home/user/soak/d%d' % k
        out = self.sh('/tmp/soakw check %s' % d, 120)
        self.sh('rm -rf %s; /tmp/soakw write %s %d %d; cp -r %s /tmp/cp%d; /tmp/soakw check /tmp/cp%d; rm -rf /tmp/cp%d; tar cf - %s | sha1sum' % (d, d, self.r.choice((1, 4, 15)), s, d, k, k, k, d), 180)

    def a_git(self):
        n = self.r.randint(5, 40)
        out = self.sh('rm -rf /tmp/g /tmp/g2; mkdir /tmp/g; cd /tmp/g; git init -q .; for i in $(seq %d); do echo $i$i > f$i; done; git add .; git commit -qm one; '
                      'for i in 1 2 3; do echo x$i >> f1; git commit -qam c$i; done; git clone -q /tmp/g /tmp/g2; git fsck 2>&1 | grep -v dangling; git -C /tmp/g2 log --oneline | wc -l; ls /tmp/g2 | wc -l' % n, 240)
        l = out.split()
        if l[-2:] != ['4', str(n)]:
            raise Bad('git: wanted 4 commits and %d files, got %s' % (n, out[-300:]))

    def a_compile(self):
        """the devkit gcc builds and runs a program; the same toolchain the owner compiles with"""
        if not self.devkit_src or not os.path.exists(self.devkit_src):
            self.counts['compile skipped'] += 1
            return
        if self.devkit_boot != self.boot_nr:
            out = self.sh('kcmd devkit status', 30)
            if 'not installed' in out:
                out = self.sh('kcmd devkit install', 300)
                if 'installed in /system/devkit' not in out:
                    raise Bad('devkit install failed: %s' % out[-240:])
            elif 'installed in /system/devkit' not in out:
                raise Bad('devkit status: %s' % out[-200:])
            self.devkit_boot = self.boot_nr
        c1 = '#include <stdio.h>'
        c2 = 'int main(){int s=0;for(int i=1;i<=100;i++)s+=i;printf("compile ok %d\\n",s);return s==5050?0:1;}'
        cmd = ("printf '%s\\n' '" + c1 + "' '" + c2 + "' > /tmp/ct.c && "
               "gcc -O2 -o /tmp/ct /tmp/ct.c && /tmp/ct && echo COMPILE_OK")
        out = self.sh(cmd, 120)
        if 'compile ok 5050' not in out or 'COMPILE_OK' not in out:
            raise Bad('the compiled program did not run: %s' % out[-240:])
        self.counts['compiles'] += 1

    def a_net(self):
        n = self.r.choice((1, 6))
        want = subprocess.run('head -c %d %s/build/kurono_base.elf | sha1sum' % (n << 20, self.tree), shell=True, capture_output=True, text=True).stdout[:40]
        f = HERE + '/web/soak.big%d' % n
        if not os.path.exists(f) or os.path.getsize(f) != n << 20:
            tf = f + '.%d' % os.getpid()
            open(tf, 'wb').write(open(self.tree + '/build/kurono_base.elf', 'rb').read(n << 20))
            os.replace(tf, f)
        want = subprocess.run(['sha1sum', f], capture_output=True, text=True).stdout[:40]
        cut = self.r.random() < 0.5
        num = self.line.nr + 1
        mark = self.m.mark()
        self.bg('(curl -s --retry 5 --retry-all-errors -m 60 http://10.0.2.100:%d/soak.big%d | sha1sum) 2>&1 | /tmp/soakw log %d' % (klib.WEB, n, num))
        if cut:
            time.sleep(self.r.random() * 0.5)
            self.m.cmd('set_link', {'name': 'n0', 'up': False})
            time.sleep(self.r.choice((0.2, 2, 6)))
            self.m.cmd('set_link', {'name': 'n0', 'up': True})
            self.counts['network cut'] += 1
        if not self.m.wait(r'@%d-end' % num, 100, mark):
            raise Bad('a download did not end in 100 s, cut=%s' % cut)
        got = re.findall(r'@%d@([^\n]*)' % num, self.m.since(mark))
        if not got or got[0][:40] != want:
            if cut:
                self.counts['download lost by the cut'] += 1
            else:
                raise Bad('a download of %d mb came out wrong: %s' % (n, got))

    def a_media(self):
        m = self.m
        mark = m.mark()
        self.sh('kos app launch mediaplayer')
        time.sleep(1.2)
        m.key('ret')
        ok = m.wait(r'\[media\] play ', 5, mark)
        for i in range(self.r.randint(0, 4)):
            m.key(self.r.choice(('n', 'spc', 'right', 'p')), hold=0.02)
            time.sleep(self.r.random() * 0.6)
        g = m.since(mark).count('[pulsegap]')
        self.counts['songs'] += bool(ok)
        self.counts['sound gaps'] += g
        if self.r.random() < 0.7:
            m.key('alt', 'f4', hold=0.03)

    def a_screen(self):
        """the screen goes off as sleep does, and the first key wakes it; programs keep running"""
        m = self.m
        mark = m.mark()
        self.bg('kcmd suspend')
        if not m.wait(r'\[screen\] off', 20, mark):
            raise Bad('the screen did not go off in 20 s')
        time.sleep(self.r.choice((0.3, 1.0, 2.0)))
        m.key('shift', hold=0.03)
        if not m.wait(r'\[screen\] on', 10, mark):
            raise Bad('the screen did not come back on')
        self.counts['screen off/on'] += 1
        time.sleep(0.4)

    def a_lock(self):
        m = self.m
        mark = m.mark()
        m.key('meta_l', 'l', hold=0.03)
        if not m.wait(r'\[lock\] lock screen up', 6, mark):
            raise Bad('super+l did not lock')
        time.sleep(self.r.choice((0.3, 1.5)))
        for i in range(4):
            m.key('ret')
            time.sleep(1.2)
            m.type('user\n', 0.02)
            if m.wait(r'\[lock\] signed in', 6, mark):
                self.counts['locked and unlocked'] += 1
                time.sleep(0.5)
                return
        raise Bad('the lock screen did not take the password')

    def a_firefox(self):
        if not self.a.ff:
            return self.a_app()
        m = self.m
        mark = m.mark()
        page = self.r.choice(('anim', 'clip', 'video', 'emoji', 'tone'))
        self.sh('kcmd open http://10.0.2.100:%d/%s.html' % (klib.WEB, page))
        if not m.wait(r'\[wl\] title [^\n]*k(anim|clip|video|emoji|tone)', 150, mark):
            raise Bad('firefox did not open %s.html in 150 s' % page)
        self.counts['firefox starts'] += 1
        for i in range(self.r.randint(1, 5)):
            self.r.choice((lambda: m.key('f11'), lambda: m.key('ctrl', 't'), lambda: m.scroll(True, 4), lambda: m.key('ctrl', 'w'), lambda: m.click(self.r.randint(300, 900), self.r.randint(200, 600))))()
            time.sleep(self.r.random())
        if self.r.random() < 0.6:
            m.key(*self.r.choice((('ctrl', 'q'), ('alt', 'f4'))), hold=0.04)
            time.sleep(1)

    def a_hog(self):
        """a while with little of something left; what else runs then may be refused, but nothing may break"""
        free = int(re.search(r'MemFree:\s+(\d+)', self.sh('grep MemFree /proc/meminfo')).group(1)) // 1024
        what = self.r.choice([('mem', max(1, free - self.r.choice((60, 120, 250)))), ('sock', 900), ('proc', 150), ('fd', 250), ('map', 3000), ('disk', 4000)])
        self.say('hog', *what)
        mark = self.m.mark()
        self.bg('/tmp/soakw hog %s %d & echo $! > /tmp/soak.hog' % what)
        self.m.wait(r'soakw hog %s has' % what[0], 120 if what[0] == 'disk' else 30, mark)
        soft = (self.a_app, self.a_windows, self.a_terminal) if what[0] == 'mem' else (self.a_app, self.a_spawn, self.a_agent, self.a_windows)
        for i in range(2):
            self.one(self.r.choice(soft), soft=True)
        for i in range(5):
            if self.sh('for p in $(cat /tmp/soak.hog 2>/dev/null); do kill -9 $p 2>/dev/null; done; rm -f /tmp/soak.hog; echo ok', 60, must=False):
                if what[0] == 'disk':
                    self.sh('rm -rf /home/user/soak/hogdisk; sync; /tmp/soakw write /tmp/afterhog 1 7', 120, must=False)
                time.sleep(0.3)
                return
        raise Bad('the shell does not come back after a time without free %s' % what[0])

    def a_swap(self):
        m = self.m
        w = self.wins()
        for x in w:
            if x['title'].strip().lower() != 'terminal':
                self.sh('kos win close %d' % x['id'], 10, must=False)
        if not any(x['title'].strip().lower() == 'terminal' for x in w):
            self.sh('kos term new', 10, must=False)
        time.sleep(1.0)
        mark = m.mark()
        self.bg('kos swap kernel self')
        if not m.wait(r'not swapped: [^\n]*|waiting for you: [^\n]*|\[hot\] leaving for|could not be done', 60, mark):
            raise Bad('kos swap kernel said nothing in 60 s')
        r = re.search(r'not swapped: [^\n]*|waiting for you: [^\n]*', m.since(mark))
        if r:
            if r.group(0).startswith('waiting'):
                self.bg('kos swap cancel')
                raise Bad(r.group(0)[:180])
            self.counts['swap refused'] += 1
            return
        self.line.reset()
        k = m.wait(r'\[hot\] KEPT|\[hot\] BACK[^\n]*', 60, mark)
        if not k:
            self.dead('the kernel swap has no end')
        m.wait(r'\[swap\] the session is back', 30, mark)
        self.devkit_boot = 0      # the new kernel's ram has no /system/devkit; the compile action installs it again
        self.sh('echo', 3, must=False)
        self.front_terminal()
        self.connect()
        self.check_files('after a kernel swap')

    def front_terminal(self):
        """after a start or a swap there is no line yet: only hands"""
        m = self.m
        time.sleep(1)
        mark = m.mark()
        if self.typed(6):
            return
        for i in range(4):
            m.key('esc')
            m.key('meta_l', 'd', hold=0.03)
            time.sleep(0.5)
            m.click(51, 85, 2)
            time.sleep(1.5)
            if self.typed(6):
                return
        self.dead('no terminal takes typed text')

    def a_power(self):
        """the power goes, at any moment; what was saved is there, whole"""
        if self.r.random() < 0.6:
            self.bg('/tmp/soakw write /home/user/soak/cut %d %d' % (self.r.choice((3, 20)), self.r.randint(1, 1 << 30)))
        self.sh('/tmp/soakw write /home/user/soak/keep 2 %d; sync' % self.r.randint(1, 1 << 30), 90)
        mark = self.m.mark()
        saved = self.a.ext4 or self.m.wait(r'\[persist\] saved', 25, mark)
        n = len(self.sh('ls /home/user/soak/keep').split('\n'))
        time.sleep(self.r.random() * 2)
        self.look()
        self.stop()
        self.boot()
        self.counts['power cuts'] += 1
        out = self.check_files('after a power cut')
        got = len(self.sh('ls /home/user/soak/keep').split('\n'))
        if saved and got < n:
            self.find('files lost', '%d of %d saved files are gone after a power cut' % (n - got, n), 'move-retry')

    def check_files(self, when):
        out = self.sh('for d in /home/user/soak/*; do /tmp/soakw check $d; done; ls -a /home/user/soak/cut 2>/dev/null | wc -l', 200)
        return out

    def a_alpine(self):
        if not self.a.alpine:
            return self.a_spawn()
        mark = self.m.mark()
        out = self.sh('kguest sh "uname -a; for i in 1 2 3; do dd if=/dev/urandom of=/tmp/a bs=1M count=4 2>/dev/null; sha1sum /tmp/a; done; echo guest-fine"', 240, must=False)
        if not out or 'guest-fine' not in out:
            raise Bad('the alpine guest did not answer: %s' % (out or '')[-300:])
        self.counts['alpine calls'] += 1
        if self.r.random() < 0.3:
            self.sh('kguest stop', 60, must=False)

    ACTS = [('terminal', 10), ('app', 14), ('close', 8), ('windows', 12), ('clip', 5), ('claude', 9), ('agent', 12), ('spawn', 6), ('files', 6), ('git', 4),
            ('net', 4), ('media', 4), ('screen', 3), ('lock', 2), ('firefox', 5), ('compile', 5), ('hog', 3), ('swap', 1), ('power', 1), ('alpine', 2)]

    def one(self, fn, soft=False):
        name = fn.__name__[2:]
        t0 = time.time()
        self.recent.append('%d %s' % (self.acts, name))
        self.counts['do ' + name] += 1
        try:
            fn()
            v = ''
        except Bad as e:
            v = str(e)
            if not soft:
                self.find('%s: %s' % (name, v), '%s: %s' % (name, v))
        self.look()
        self.say('%4d %-9s %5.1f s  %s' % (self.acts, name, time.time() - t0, v[:200]))

    def quiet(self):
        """everything closed; then the numbers a leak shows in"""
        for i in range(8):
            self.sh('for p in $(cat /tmp/soak.agents /tmp/soak.hog /tmp/soak.spawn 2>/dev/null); do kill -9 $p 2>/dev/null; done; rm -f /tmp/soak.agents /tmp/soak.hog /tmp/soak.spawn; for n in claude claude-real curl git texteditor editor firefox files filemanager mediaplayer denji settings clock calculator camera store taskmanager taskmgr; do killall $n 2>/dev/null; done; rm -rf /home/user/soak/hogdisk; true', 60, must=False)
            w = self.wins()
            if not w:
                break
            for x in w:
                self.sh('kos win close %d' % x['id'], must=False)
            time.sleep(1)
        time.sleep(6)
        self.sh('/tmp/soakw stat')
        mark = self.m.mark()
        self.sh('/tmp/soakw stat')
        s = re.findall(r'soakw stat ([^\n]*)', self.m.since(mark))
        d = {k: int(v) for k, v in re.findall(r'(\w+)=(-?\d+)', s[-1])} if s else {}
        d.update(acts=self.acts, boot=self.boot_nr, ps=len(self.sh('kos ps --all').split('\n')), wins=len(w))
        r = re.findall(r'\[reap\] freed=\d+ pending=(\d+) leaked=(\d+) heap_kb=(\d+)', self.m.text())
        if r:
            d['heap_kb'] = int(r[-1][2])
        self.stats.append(d)
        self.say('numbers', json.dumps(d))
        self.sh('kos term new')

    def leaks(self):
        """growth per 100 actions within one start, and when it would run out"""
        out = []
        for b in {s['boot'] for s in self.stats}:
            st = [x for x in self.stats if x['boot'] == b and 'free' in x]
            if len(st) < 2:
                continue
            s = st[1:] if len(st) >= 3 or st[0]['acts'] == 0 else st      # the first holds what is loaded once
            if len(s) < 2:
                continue
            for k, room in (('free', s[0]['free']), ('heap_kb', None), ('procs', None), ('ps', None), ('pt', None), ('handles', None)):
                if k not in s[0]:
                    continue
                x, y = [v['acts'] for v in s], [v.get(k, 0) for v in s]
                mx, my = sum(x) / len(x), sum(y) / len(y)
                den = sum((a - mx) ** 2 for a in x) or 1
                g = 100 * sum((a - mx) * (c - my) for a, c in zip(x, y)) / den
                out.append('start %d: %s %+.1f per 100 actions (%s)%s' % (b, k, g, ' '.join(map(str, y)), ', empty after %d actions' % (-100 * room / g) if k == 'free' and g < 0 else ''))
        return out

    def stop(self):
        if getattr(self, 'shuffle', None):
            self.shuffle.on = False
        if self.m:
            self.vm_s, self.b0 = self.vm_s + time.time() - self.b0, time.time()
            self.m.kill()

    def run(self):
        a = self.a
        self.say('soak seed=%d cpus=%d ram=%s flags="%s" shuffle=%d ff=%d ext4=%d build=%s' % (a.seed, klib.SMP, klib.MEM, a.flags, a.shuffle, a.ff, a.ext4, self.tree))
        acts = [(n, w) for n, w in self.ACTS if (not a.only or n in a.only) and n not in a.without]
        self.disk()
        deaths = 0
        up = False
        while self.acts < a.actions and time.time() - self.T0 < a.minutes * 60 and deaths < a.deaths:
            if up and a.suite_wait > 0 and os.path.isdir('$HOME/kw/fast') and any(x.startswith('suite-') and x.endswith('.wants') for x in os.listdir('$HOME/kw/fast')):
                self.say('another suite wants the pc: waiting up to %d s' % a.suite_wait)
                self.m.cmd('stop')
                end = time.time() + a.suite_wait
                while time.time() < end and any(x.startswith('suite-') and x.endswith('.wants') for x in os.listdir('$HOME/kw/fast')):
                    time.sleep(3)
                if any(x.startswith('suite-') and x.endswith('.wants') for x in os.listdir('$HOME/kw/fast')):
                    self.say('the suite is still running; going on in a shared slot')
                self.m.cmd('cont')
            try:
                if not up:
                    self.boot()
                    up = True
                    if a.leak:
                        self.quiet()
                self.acts += 1
                self.one(getattr(self, 'a_' + self.r.choices([n for n, _ in acts], [w for _, w in acts])[0]))
                if self.acts % 10 == 0 and self.sh('echo alive', 45, must=False) is None:
                    if self.sh('echo alive', 45, must=False) is None:
                        self.dead('the guest does not answer for 90 s')
                if a.leak and self.acts % a.leak == 0:
                    self.quiet()
            except Dead:
                deaths += 1
                self.stop()
                up = False
            except NotRun as e:
                self.say('NOT RUN', e)
                if self.m.p.poll() is not None:
                    deaths += 1
                    up = False
                    self.stop()
            except Bad as e:
                self.find('soak: ' + str(e), str(e))
        if up:
            self.look()
            self.keep_log(8 << 20)
        self.stop()
        self.report()
        shutil.rmtree(self.d, ignore_errors=True)
        return 1 if [f for f in self.found.values() if not f['owner']] else 0

    def report(self):
        c = self.counts
        worth = {k: c[k] / v for k, v in NORMAL.items() if c[k]}
        self.say('---- %d actions in %.1f min, %.1f min of them with the machine up' % (self.acts, (time.time() - self.T0) / 60, self.vm_s / 60))
        self.say('done: ' + ', '.join('%s %d' % (k, v) for k, v in sorted(c.items())))
        self.say('worth in hours of normal use, by the laptop\'s rates: ' + ', '.join('%s %.1f' % (k, v) for k, v in worth.items()))
        if self.lat:
            l = sorted(self.lat)
            self.say('typed line to its answer: median %.2f s, 95 %% %.2f s, worst %.2f s of %d' % (l[len(l) // 2], l[len(l) * 95 // 100], l[-1], len(l)))
        for x in self.leaks():
            self.say('leak: ' + x)
        for k, f in self.found.items():
            self.say('FOUND %dx %s first after %d actions, %.0f s, start %d: %s | before: %s' % (f['n'], f['owner'] and '(' + f['owner'] + ')', f['act'], f['at'], f['boot'], f['text'], ', '.join(f['after'][-6:])))
        self.say('%d kind(s) of failure; everything in %s' % (len(self.found), self.out))
        json.dump(dict(seed=self.a.seed, counts=c, found=self.found, stats=self.stats, worth=worth, args=vars(self.a)), open(self.out + '/result.json', 'w'), indent=1)


def sparse_into(src, dst):
    """the parts of a sparse file that hold something, into a file of zeros that is there already"""
    with open(src, 'rb') as s, open(dst, 'r+b') as d:
        n, at = os.path.getsize(src), 0
        while at < n:
            try:
                at = os.lseek(s.fileno(), at, os.SEEK_DATA)
            except OSError:
                break
            end = os.lseek(s.fileno(), at, os.SEEK_HOLE)
            s.seek(at)
            d.seek(at)
            while at < end:
                b = s.read(min(1 << 20, end - at))
                d.write(b)
                at += len(b)


def main(argv):
    ap = argparse.ArgumentParser(prog='ktest soak', description='cpus and ram: KTEST_SMP, KTEST_MEM')
    ap.add_argument('--seed', type=int, default=int(time.time()) % 100000)
    ap.add_argument('--actions', type=int, default=300)
    ap.add_argument('--minutes', type=float, default=600)
    ap.add_argument('--flags', default='')
    ap.add_argument('--only', type=lambda s: s.split(','), default=[])
    ap.add_argument('--without', type=lambda s: s.split(','), default=[])
    ap.add_argument('--shuffle', type=int, default=1, help='take host cpus away at random')
    ap.add_argument('--ff', type=int, default=0, help='with firefox (the disk without claude then: the store has room for one)')
    ap.add_argument('--ext4', type=int, default=0)
    ap.add_argument('--alpine', default='', help='folder with ALPINE.IMG ALPKERN.BIN ALPINIT.BIN')
    ap.add_argument('--leak', type=int, default=100, help='numbers every N actions')
    ap.add_argument('--stall', type=int, default=3000, help='a cpu held longer than this many ms is a failure')
    ap.add_argument('--deaths', type=int, default=6)
    ap.add_argument('--wav', type=int, default=0)
    ap.add_argument('--devkit', default='', help='DEVKIT.TAR for the compile actions (or KTEST_DEVKIT)')
    ap.add_argument('--suite-wait', type=float, default=0, help='seconds to yield to another full suite before going on')
    ap.add_argument('-k', '--clone', default='')
    a = ap.parse_args(argv)
    tree = a.clone or os.path.realpath(HERE + '/../..')
    if not os.path.isdir(tree):
        tree = '$HOME/kw/wt/' + tree
    if os.path.exists('/usr/bin/musl-gcc'):
        tmp = HERE + '/web/soakw.%d' % os.getpid()
        subprocess.run(['musl-gcc', '-O1', '-static', '-o', tmp, HERE + '/data/soakw.c'], check=True, capture_output=True)
        os.replace(tmp, HERE + '/web/soakw')
    return Soak(a, tree).run()


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
