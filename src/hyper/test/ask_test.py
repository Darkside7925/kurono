#!/usr/bin/env python3
# the hypervisor's questions with the mini kernel: presses the keys, reads what came of it and
# searches the whole memory for what was typed. usage: ask_test.py OUTDIR [name..]. OUTDIR holds
# mini.elf from run_mini.sh.
import os, re, socket, subprocess, sys, time
OUT, PW, WORD = sys.argv[1] if len(sys.argv) > 1 else '.', 'Birne-7431-test', 'moonboat harbor'
names = {'-': 'minus', ' ': 'spc', '\n': 'ret', '.': 'dot'}
bad = []

class Vm:
    def __init__(self, args, tag, keep=None, extra=(), smp=4):
        self.log, self.tag = '%s/%s.log' % (OUT, tag), tag
        for f in (self.log, OUT + '/mon'):
            if os.path.exists(f): os.unlink(f)
        ram = '%s/%s.ram' % (OUT, tag)
        if keep: os.rename(keep, ram)
        elif os.path.exists(ram): os.unlink(ram)
        self.ram = ram
        self.p = subprocess.Popen(['qemu-system-x86_64', '-enable-kvm', '-cpu', 'host', '-machine', 'pc,memory-backend=m', '-object', 'memory-backend-file,id=m,size=256M,share=on,mem-path=' + ram,
                                   '-m', '256M', '-smp', str(smp), '-vga', 'none', '-device', 'VGA,vgamem_mb=64', '-kernel', OUT + '/mini.elf', '-append', args, '-display', 'none', '-no-reboot', '-device', 'isa-debug-exit,iobase=0xf4,iosize=4',
                                   '-serial', 'file:' + self.log, '-monitor', 'unix:%s/mon,server,nowait' % OUT, *extra], stderr=subprocess.DEVNULL)
        for _ in range(200):
            try: self.s = socket.socket(socket.AF_UNIX); self.s.connect(OUT + '/mon'); break
            except OSError: time.sleep(0.02)
        self.at = 0
    def text(self):
        try: return open(self.log, 'rb').read().decode('latin1')
        except OSError: return ''
    def wait(self, rx, t=20):
        end = time.time() + t
        while time.time() < end:
            m = re.search(rx, self.text()[self.at:])
            if m: self.at += m.end(); return m
            if self.p.poll() is not None: m = re.search(rx, self.text()[self.at:]); return m
            time.sleep(0.01)
        bad.append('%s: no "%s"' % (self.tag, rx)); print('FAIL', bad[-1]); return None
    def cmd(self, c):
        try: self.s.send((c + '\n').encode()); time.sleep(0.012)
        except OSError: return              # it has switched itself off
        self.s.setblocking(False)
        try: self.s.recv(65536)
        except OSError: pass
        self.s.setblocking(True)
    def key(self, k, hold=12): self.cmd('sendkey %s %d' % (k, hold)); time.sleep(hold / 1000 + 0.004)
    def type(self, s):
        for c in s: self.key('shift-' + c.lower() if c.isupper() else names.get(c, c))
    def three(self): self.key('ctrl-alt-delete', 30)
    def shot(self, name): self.cmd('screendump %s/%s.ppm' % (OUT, name)); time.sleep(0.15)
    def end(self):
        try: self.p.wait(15)
        except subprocess.TimeoutExpired: self.p.kill()

def want(vm, rx, value, what):
    m = vm.wait(rx + r' -> (\d+) ms (\d+)')
    ok = bool(m) and int(m.group(1)) == value
    print('ok  ' if ok else 'FAIL', what, m.group(0).split('] ')[-1] if m else '')
    if not ok: bad.append(what)
    return int(m.group(2)) if m else 0

def codes(s):       # what the keyboard sent for it, make codes only
    s = s.replace('\n', '')
    rows = {0x02: '1234567890-=', 0x10: 'qwertyuiop[]', 0x1E: 'asdfghjkl', 0x2C: 'zxcvbnm,./', 0x39: ' '}
    return [next(b + r.index(c) for b, r in rows.items() if c in r) for c in s.lower()]
def scan(vm, secrets, what):
    """every byte of the guest's memory, except where the hypervisor says it lives"""
    m = open(vm.ram, 'rb').read(); own = re.search(r'\[mini\] own (\w+) (\w+)', vm.text())
    lo, n = int(own.group(1), 16), int(own.group(2), 16)
    for name, s in secrets:
        c = codes(s) if isinstance(s, str) else None
        pats = {'bytes': s.encode() if isinstance(s, str) else s}
        if c: pats['codes'] = bytes(c); pats['codes and releases'] = b''.join(bytes([x, x | 0x80]) for x in c); pats['16 bit'] = b''.join(bytes([ord(x), 0]) for x in s)
        for kind, p in pats.items():
            at, hits, inside = -1, [], 0
            while (at := m.find(p, at + 1)) >= 0:
                if lo <= at < lo + n: inside += 1
                else: hits.append(hex(at))
            ok = not hits
            print('ok  ' if ok else 'FAIL', what, name, 'as', kind, '- outside the hypervisor:', hits or 'nothing', '- inside:', inside)
            if not ok: bad.append('%s found in memory' % name)

def misc():
    v = Vm('h=1 n=4 q=1', 'misc')
    v.wait('type abc'); v.type('abc')
    v.wait('press the three'); v.key('x'); v.three(); time.sleep(0.6); v.shot('nobody'); v.type(PW); v.key('esc')
    v.wait('and nobody reads'); time.sleep(0.2); v.three(); time.sleep(3.2); v.shot('nobody2'); v.key('esc')
    v.wait('ask 1'); time.sleep(0.4); v.shot('asked'); v.type('hello\n'); v.key('esc'); want(v, 'said 1', 2, 'escape says no, typing without the three keys does nothing')
    v.wait('ask 2'); time.sleep(0.4); v.shot('asked2'); v.three(); time.sleep(0.2); v.type('Wrong-one\n'); time.sleep(0.4); v.type(PW); v.shot('answer'); v.type('\n'); want(v, 'said 2', 1, 'wrong once, then right')
    v.wait('ask 3'); v.three()
    for _ in range(3): v.type('nonono\n'); time.sleep(0.4)
    want(v, 'said 3', 2, 'three wrong ones are a no')
    for n, r in ((4, 2), (5, 2), (6, 6), (7, 6)):       # the third no: from here on refused without a picture
        if n < 6: time.sleep(0.3); v.key('esc')
        want(v, 'said %d' % n, r, 'no number %d in a row' % (n - 2))
    v.end()
    for l in re.findall(r'\[mini\].*', v.text()): print('   ', l.strip())
    if 'FAIL' in v.text(): bad.append('misc')
def tiles():
    v = Vm('h=1 n=4 q=2 k=1', 'tiles')
    v.wait('setup'); time.sleep(0.8); v.shot('word1'); v.type('kurono\n'); time.sleep(0.2); v.shot('word2'); v.key('end')
    for _ in range(8): v.key('backspace')
    v.type(WORD); v.shot('word3'); v.type('\n'); time.sleep(0.2); v.shot('word4'); v.type('\n'); time.sleep(0.5); v.shot('code'); c = shown_code(v); v.type('\n'); time.sleep(0.3)
    v.key('down'); v.key('spc'); time.sleep(0.2); v.shot('spares'); v.type('\n'); time.sleep(0.3); v.shot('ok')
    want(v, 'said setup', 7, 'the word is set'); want(v, 'said setup again', 9, 'a second time is refused'); want(v, 'spares', 13, 'the choice of the third tile')
    c = c.pop() if len(c) == 1 else 'none'; c2 = answers(v, c)
    gone = shown_code(v); print('ok  ' if not gone else 'FAIL', 'no code is left in the hypervisor either'); bad.extend(['code left'] if gone else [])
    scan(v, [('the rescue code', c), ('the second one', c2), ('the same without spaces', c.replace(' ', '')), ('the password', PW), ('the word', WORD), ('the key', bytes(range(0xA0, 0xC0)))], 'memory:'); v.end()
    rec = re.search(r'\[mini\] record (\w+)', v.text()).group(1)
    raw = b''.join(bytes.fromhex(rec[i:i + 16])[::-1] for i in range(0, len(rec), 16))
    print('ok  ' if WORD.encode() not in raw and len(raw) == 192 else 'FAIL', 'the record is closed,', len(raw), 'bytes')
    return v
def shown_code(v):
    """the test may look into the hypervisor's memory from outside: the code while it is on the screen"""
    own = re.search(r'\[mini\] own (\w+) (\w+)', v.text()); lo, n = int(own.group(1), 16), int(own.group(2), 16)
    f = open(v.ram, 'rb'); f.seek(lo)
    return {x.decode() for x in re.findall(rb'(?:[0-9A-HJKMNP-TV-Z]{4} ){3}[0-9A-HJKMNP-TV-Z]{4}', f.read(n))}
def answers(v, code):
    v.wait('ask 1'); v.three(); time.sleep(0.3); v.shot('with-word'); v.type(PW + '\n'); want(v, 'said 1', 1, 'asked and allowed')
    v.wait('another password'); time.sleep(0.3); v.shot('newpw'); v.key('esc'); want(v, 'said new', 2, 'another password without the old one: no')
    v.wait('forgotten'); v.three(); time.sleep(0.3); v.type('0000 0000 0000 0000\n'); time.sleep(0.5); v.shot('rescue'); v.type(code.lower() + '\n'); time.sleep(2.0); v.shot('code2')
    c2 = shown_code(v); print('ok  ' if len(c2) == 1 and code not in c2 else 'FAIL', 'a used code is replaced by a new one'); v.type('\n')
    if len(c2) != 1 or code in c2: bad.append('new code')
    want(v, 'said rescue', 1, 'the rescue code opens it')
    want(v, 'a password after the code', 1, 'then another password is taken without the old one'); v.wait('back'); time.sleep(0.4); v.key('esc'); want(v, 'and back', 2, 'once: the next change asks again')
    v.wait('scan', 30)
    return c2.pop() if c2 else ''
def again():
    """switched off and on: the word is still there, from the record alone"""
    v = Vm('h=1 n=4 q=3 k=2', 'again', keep=OUT + '/tiles.ram')
    want(v, 'a password from kurono, the same', 1, 'the password was kept as well'); v.wait('ask 1'); v.three(); time.sleep(0.4); v.shot('with-word-again'); v.type(PW + '\n'); want(v, 'said 1', 1, 'asked and allowed'); v.p.kill(); v.p.wait()
def water(smp=4):
    """the three tiles at 2560x1600: how long a picture takes; and pictures of the way from one to the next"""
    for smp in (int(os.environ.get('WATER_SMP', '4')),):
        v = Vm('h=1 n=%d q=2 k=1 r=2' % smp, 'water', smp=smp)
        v.wait('setup'); time.sleep(1.5); v.shot('w-word'); v.type('moonboat harbor'); time.sleep(0.3); v.shot('w-typed'); v.type('\n'); time.sleep(0.4); v.type('\n')
        for i in range(8): v.shot('w-pour%d' % i)
        time.sleep(1.5); v.shot('w-code'); v.type('\n'); time.sleep(2.5); v.shot('w-spares'); v.type('\n'); time.sleep(1.2); v.shot('w-ok'); v.wait('said setup'); v.p.poll()
        time.sleep(0.5); print('   ', smp, 'cpus:', re.findall(r'water, ([^>]*) -> (\d+)', v.text())); v.p.kill(); v.p.wait()
def twice():
    """with the build of LATE=1: every cpu is told to stop a second time while the first signal is still being
    taken. kurono counts the nmis it gets: none of these may be among them"""
    many(40)
    m = re.search(r'0\.1 ms -> (\d+)', open(OUT + '/many.log').read())
    if not m or int(m.group(1)) < 60: bad.append('twice: not the build of LATE=1, nothing was tried'); print('FAIL', bad[-1])
def many(rounds=200):
    v = Vm('h=1 n=4 q=4' + (' c=%d' % (rounds // 10) if rounds != 200 else ''), 'many'); t0 = time.time(); done = lambda: len(re.findall(r'\[mini\] (?:ask|yes)', v.text())); again = 0
    v.wait(r'\[mini\] ask'); time.sleep(0.05)
    for i in range(1, rounds + 1):
        for k in range(5):      # the three keys a moment too early find nobody asking: once more then
            v.three(); v.type(PW + '\n'); end = time.time() + 1.5
            while done() <= i and time.time() < end: time.sleep(0.005)
            if done() > i: break
            again += 1
    want(v, 'yes', rounds, '%d in a row' % rounds); print('     seconds', round(time.time() - t0), 'pressed too early', again); v.end()
    for l in re.findall(r'\[mini\] (?:ok|FAIL|long|tries).*', v.text()): print('   ', l.strip())
    if 'FAIL' in v.text(): bad.append('many')
def two():
    v = Vm('h=1 n=4 q=5', 'two'); t0 = time.time()
    v.wait(r'\[mini\] ask')
    while not re.search('yes there -> .*', v.text()) and time.time() - t0 < 120 and v.p.poll() is None: v.three(); time.sleep(0.1); v.type(PW + '\n'); time.sleep(0.2)
    v.end(); t = v.text(); print('\n'.join('    ' + l.strip() for l in re.findall(r'\[mini\] (?:FAIL|yes).*', t)))
    m = [int(x) for x in re.findall(r'yes (?:here|there) -> (\d+)', t)]
    if len(m) != 2 or sum(m) < 30 or 'FAIL' in t: bad.append('two')
def dies():
    n = {}
    for i in range(20):
        v = Vm('h=1 n=4 q=6 b=0', 'dies'); time.sleep(0.7); late = 'kurono died' not in v.text(); v.key('esc') if late else None; m = v.wait(r'kurono died|\[hyper\] (trap|vmresume|a vt-d).*', 15); r = m.group(0) if m else 'nothing'; r += ' after the answer' if late and m else ''; n[r] = n.get(r, 0) + 1
        if i == 0: time.sleep(0.5); v.shot('died')
        v.p.kill(); v.p.wait()
    print('    the other cpu dies as a question comes, 20 starts:', n)
    if sum(c for r, c in n.items() if r.startswith('kurono died')) != 20: bad.append('dies')
def nokeys():
    v = Vm('h=1 n=4 q=7', 'nokeys', extra=['-machine', 'i8042=off']); time.sleep(4); v.p.kill(); v.p.wait()
    print('\n'.join('    ' + l.strip() for l in re.findall(r'\[mini\].*', v.text())))
    if 'said without a keyboard -> 4' not in v.text(): bad.append('nokeys')
def nobody():
    v = Vm('h=1 n=4 q=8', 'nobody'); v.wait('ask'); m = want_t(v); v.end()
def want_t(v):
    m = v.wait(r'said -> (\d+) ms (\d+)', 80); print('ok  ' if m and m.group(1) == '3' else 'FAIL', 'nobody there:', m and m.group(0))
    if not m or m.group(1) != '3': bad.append('timeout')
if __name__ == '__main__':
    for n in sys.argv[2:] or ['misc', 'tiles', 'again', 'many', 'two', 'dies', 'nokeys', 'nobody']:
        print('==', n, flush=True); globals()[n]()
    print('ALL GOOD' if not bad else 'BAD: ' + '; '.join(bad)); sys.exit(bool(bad))
