#!/usr/bin/env python3
# the hypervisor's questions in the real system: boots the build of a clone in a machine of
# ktest's, with a keyboard on the old controller and, if wanted, a tpm of its own.
#   ask_vm.py CLONE NAME..      names: see the end. KTEST_HOME holds the disks.
import hashlib, os, re, shutil, subprocess, sys, time
HERE = os.path.dirname(os.path.realpath(__file__))
sys.path.insert(0, HERE + '/../ktest'); sys.path.insert(0, HERE + '/../../src/hyper/test'); sys.dont_write_bytecode = True
import klib
TREE = sys.argv[1] if '/' in sys.argv[1] else '$HOME/kw/wt/' + sys.argv[1]
OUT = os.environ.get('ASK_OUT', klib.FAST + '/ask'); os.makedirs(OUT, exist_ok=True)
PW, WORD = 'user', 'moonboat harbor'            # the password of the account every test start makes for itself
KEEP = 'kurono.hyper=1 kurono.kui.open=terminal '
real = subprocess.Popen
extra, with_usb = [], False
def popen(c, *a, **k):
    if isinstance(c, list) and c and c[0] == klib.QEMU:
        if not with_usb:
            i = c.index('usb-kbd,bus=xhci.0'); c = c[:i - 1] + c[i + 1:]
        c = c + extra
    return real(c, *a, **k)
klib.subprocess.Popen = popen
bad = []; last = []
def ok(what, good, more=''):
    print('ok  ' if good else 'FAIL', what, more, flush=True)
    if not good: bad.append(what)
    return good

class Tpm:
    def __init__(self, d):
        self.d = d; os.makedirs(d, exist_ok=True); self.p = None
    def args(self):
        if self.p and self.p.poll() is None: self.p.terminate(); self.p.wait(5)
        self.p = real(['swtpm', 'socket', '--tpmstate', 'dir=' + self.d, '--ctrl', 'type=unixio,path=%s/sock' % self.d, '--tpm2'])
        import atexit; atexit.register(lambda p=self.p: p.poll() is None and p.kill()); time.sleep(0.3)
        return ['-chardev', 'socket,id=tpmc,path=%s/sock' % self.d, '-tpmdev', 'emulator,id=tpm0,chardev=tpmc', '-device', 'tpm-crb,tpmdev=tpm0']

def disk(name, flags, base=klib.prepared_disk):
    sig = klib.build_signature(TREE); klib.use(sig); shutil.copyfile(TREE + '/build/hyper/hyper.elf', OUT + '/hyper.elf')
    prep = base(TREE, sig); d = OUT + '/' + name
    shutil.rmtree(d, ignore_errors=True); os.makedirs(d)
    klib.overlay(d + '/disk.qcow2', prep)
    flag(d, flags)
    shutil.copyfile(klib.GOLD + '/laptop.vars', d + '/vars')
    return d
def flag(d, flags):
    with klib.fatmount(d + '/disk.qcow2') as m: klib.put_flags(m, TREE, flags, d)
def start(d, tpm=None, wait=True, res='1280x800', wav=None):
    global extra
    extra = tpm.args() if tpm else []
    klib.path5(d + '/vars')
    if os.path.exists(d + '/ram'): os.unlink(d + '/ram')
    m = klib.Machine(d, d + '/disk.qcow2', d + '/vars', d + '/ram', share=True, res=res, wav=wav)
    last[:] = [m]; klib.boot_menu(m)
    if wait:
        m.expect(r'ring-3 terminal start', 120, 'no terminal'); time.sleep(4)
        mark = m.mark(); m.type('k(){ "$@" 2>&1|sed s/^/@@/ >/dev/kmsg; echo @@end >/dev/kmsg; }\nk echo ready; clear\n')
        m.expect(r'@@ready', 20, 'the shell does not answer', after=mark)
    return m
def three(m): m.key('ctrl', 'alt', 'delete', hold=0.04)
def shot(m, n): shutil.copyfile(m.snap(n), '%s/%s.png' % (OUT, n))
def lines(m): return [l for l in m.text().split('\n') if '[hyper]' in l]
def tile(m, t=8, there=True):
    """waits for the panel (or for its end) by its own dark colour: kurono writes no log while it stands still"""
    end = time.time() + t
    while time.time() < end:
        w, h, rgb = m.screen(); px = lambda x, y: rgb[(y * w + x) * 3:(y * w + x) * 3 + 3]
        lit = all(max(abs(a - b) for a, b in zip(px(w // 2 + dx, h // 2 + dy), (11, 15, 17))) < 3 for dx in (-195, 195) for dy in (10, 40))
        if lit == there: return True
        time.sleep(0.03)
    return False
def asked(m, cmd):
    mark = m.mark(); m.type(cmd + '\n')
    if not tile(m): raise klib.Bad('no question for ' + cmd)
    time.sleep(0.2); return mark
def answer(m, text): three(m); time.sleep(0.25); m.type(text + '\n')
def yes(m, mark): m.expect(r'\[admin\] approved', 8, 'not allowed', after=mark)
def no(m, mark): m.expect(r'\[admin\] denied', 8, 'not denied', after=mark)
def speed(m, mark):
    return ' '.join('%s %.1f' % (a.strip(), int(b) / 10) for a, b in re.findall(r'in 0\.1 ms: ([a-z ]+?) (\d+)', m.text()[mark:]))

def scan(m, d, secrets, what):
    at = int(re.search(r'\[hyper\] lives at (?:0x)?([0-9A-Fa-f]+)', m.text()).group(1), 16); mb = int(re.search(r'keeps (\d+) mb', m.text()).group(1)) << 20
    m.cmd('stop'); ram = open(d + '/ram', 'rb').read(); m.cmd('cont')
    from ask_test import codes
    for name, s in secrets:
        pats = {'bytes': s if isinstance(s, bytes) else s.encode()}
        if isinstance(s, str) and len(s) > 7: c = codes(s); pats['codes'] = bytes(c); pats['codes and releases'] = b''.join(bytes([x, x | 0x80]) for x in c); pats['16 bit'] = b''.join(bytes([ord(x), 0]) for x in s)
        for kind, p in pats.items():
            q, out, inside = -1, [], 0
            while (q := ram.find(p, q + 1)) >= 0:
                # 2 GB at 0, the rest of the address space above is not ram here
                if at <= q < at + mb: inside += 1
                else: out.append(hex(q))
            ok('%s %s as %s is nowhere in kurono\'s memory' % (what, name, kind), not out, '%s, inside the hypervisor %d' % (out[:4], inside))
    return ram, at, mb
def symbol(n):
    t = subprocess.run(['nm', OUT + '/hyper.elf'], capture_output=True, text=True).stdout
    return next(int(l.split()[0], 16) for l in t.split('\n') if l.endswith(' ' + n)) - 0xFFFFFFFF80000000

def basic():
    d = disk('basic', KEEP); m = start(d)
    for l in lines(m)[:30]: print('   ', l.strip()[:150])
    shot(m, 'desk'); m.type('k hyper status\n'); m.expect(r'@@end', 10); print('\n'.join('    ' + l for l in re.findall(r'@@(.*)', m.text())[-8:]))
    mark = asked(m, 'echo x >/etc/hv1.txt'); shot(m, 'k-asked'); m.type('hello there\n'); time.sleep(0.2); m.key('esc'); no(m, mark); ok('escape: denied; typing before the three keys counts for nothing', True, speed(m, mark))
    time.sleep(0.5); mark = asked(m, 'echo x >/etc/hv1.txt'); three(m); time.sleep(0.4); shot(m, 'k-answer'); m.type(PW + '\n'); yes(m, mark); ok('allowed', True, speed(m, mark)); time.sleep(0.4); shot(m, 'k-after')
    time.sleep(16); mark = asked(m, 'echo x >/etc/hv2.txt'); three(m)
    for i in range(3): m.type('wrong%d\n' % i); time.sleep(0.6)
    no(m, mark); ok('three wrong passwords: denied', True)
    mark = m.mark(); m.type('k ls /etc/hv1.txt /etc/hv2.txt\n'); m.expect(r'@@end', 10, after=mark); t = m.text()[mark:]
    ok('the allowed file is there, the other one is not', '/etc/hv1.txt' in t and 'hv2.txt: No such' in t)
    # nobody asks: the picture comes back to the pixel
    time.sleep(2); box = (0, 40, 1280, 700); a = m.region(*box); three(m); ok('the three keys alone: the hypervisor answers', tile(m)); time.sleep(0.3); shot(m, 'k-nobody'); m.type('typed at nobody'); m.key('esc'); tile(m, 4, False); time.sleep(0.8)
    c = m.region(*box); n = sum(1 for i in range(0, len(a), 3) if a[i:i + 3] != c[i:i + 3]); ok('and the old picture is back', n < 400, '%d pixels differ (the cursor of the terminal blinks)' % n)
    m.type('\nk echo typed fine\n'); ok('the keyboard is kurono\'s again', bool(m.wait(r'@@typed fine', 8)))
    return d, m
PW2 = 'Birne-7431-test'                         # made up for this test. it is put in as a check value: kurono never has it
def status(m):
    mark = m.mark(); m.type('k hyper status\n'); m.expect(r'Keyboard: ', 20, 'no status', after=mark); time.sleep(0.5); return m.text()[mark:]
def tiles(m, how='set'):
    mark = m.mark(); m.type('hyper word\n'); time.sleep(2.2); shot(m, 't-word')
    if how == 'set': m.type(WORD); time.sleep(0.3); m.type('\n'); time.sleep(0.4); shot(m, 't-word2'); m.type('\n')
    else: m.key('esc')
    time.sleep(1.6); shot(m, 't-code'); code = seen_code(m); m.type('\n'); time.sleep(1.6); shot(m, 't-spares'); m.type('\n'); m.expect(r'9 = not possible: \d', 15, 'the tiles did not end', after=mark)
    print('   ', ' '.join(re.findall(r'(?:0\.01 ms for a picture|pictures a second): \d+', m.text()[mark:]))); time.sleep(1); return code
def own(m): return int(re.search(r'\[hyper\] lives at (?:0x)?([0-9A-Fa-f]+)', m.text()).group(1), 16), int(re.search(r'keeps (\d+) mb', m.text()).group(1)) << 20
def inside(m, off, n):
    at, _ = own(m)
    with open(m.ram, 'rb') as f: f.seek(at + off); return f.read(n)
def seen_code(m):
    x = {c.decode() for c in re.findall(rb'(?:[0-9A-HJKMNP-TV-Z]{4} ){3}[0-9A-HJKMNP-TV-Z]{4}', inside(m, 0, own(m)[1]))}
    return x.pop() if len(x) == 1 else ''
def again(d, tpm=None, flags=None, res='1280x800'):
    if flags: flag(d, flags)
    return start(d, tpm, res=res)

PWC = r"""
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include "settings_proto.h"
int main(int c, char** v) {
    static struct KssReq r; static struct KssReply p; struct sockaddr_un a = { AF_UNIX }; r.magic = KSS_MAGIC; r.kind = KSS_ACTION;
    strcpy(r.action, "user.passwd"); strcpy(r.key, v[1]); sprintf(r.val, "%s\n%s", v[2], v[3]); strcpy(a.sun_path, KSS_PATH);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0); connect(fd, (struct sockaddr*)&a, sizeof(a)); write(fd, &r, sizeof(r));
    size_t g = 0; while (g < sizeof(p)) { ssize_t n = read(fd, (char*)&p + g, sizeof(p) - g); if (n > 0) g += n; else usleep(20000); }
    FILE* k = fopen("/dev/kmsg", "w"); fprintf(k, "@@pw ok=%u %s\n", p.ok, p.why); return 0;
}
"""
served = []
def web():
    if served: return
    import functools, threading; from http.server import ThreadingHTTPServer, SimpleHTTPRequestHandler
    os.makedirs(OUT + '/web', exist_ok=True); served.append(1)
    class Quiet(SimpleHTTPRequestHandler):
        def log_message(self, *a): pass
    threading.Thread(target=ThreadingHTTPServer(('127.0.0.1', klib.WEB), functools.partial(Quiet, directory=OUT + '/web')).serve_forever, daemon=True).start()
def fetch(m, name): web(); mark = m.mark(); m.type('wget -qO /tmp/%s http://10.0.2.100:%d/%s; chmod +x /tmp/%s; k echo here\n' % (name, klib.WEB, name, name)); m.expect(r'@@here', 30, 'not fetched: ' + name, after=mark)
def passwd(m, old, new):
    web(); open(OUT + '/web/pw.c', 'w').write(PWC)
    subprocess.check_call(['g++', '-static', '-O1', '-fpermissive', '-w', '-x', 'c++', '-I' + TREE + '/src/system', OUT + '/web/pw.c', '-o', OUT + '/web/pw'])
    fetch(m, 'pw'); m.type('/tmp/pw user %s %s\n' % (old, new))

def keep():
    """word, rescue code and password over real restarts, with a tpm; then another tpm, then none"""
    d = disk('keep', KEEP); t = Tpm(d + '/tpm'); m = start(d, t)
    ok('the key comes out of the security chip', 'security chip' in status(m) and 'no security chip' not in m.text())
    code = tiles(m); ok('a rescue code was shown', bool(code)); st = status(m); ok('word and code are set', 'Word: set' in st and 'Rescue code: set' in st)
    mark = m.mark(); passwd(m, PW, PW2); m.expect(r'@@pw ok=1', 20, 'the account did not take it', after=mark)
    # the account has another one now: the hypervisor wants the old one first
    ok('a changed password is not taken silently', tile(m, 40)); time.sleep(0.3); shot(m, 't-newpw'); answer(m, PW)
    m.expect(r'administrator password, 1 = taken: 1', 15, after=mark); m.expect(r'record is on the disk', 30, after=mark); time.sleep(20)
    # the next start: nobody typed or stored the new password in this kurono, ever
    m.kill(); flag(d, KEEP + 'kurono.gui.run=ver'); m = start(d, t); st = status(m); ok('after another restart word, code and password are there', 'Word: set' in st and 'password: known' in st and 'Rescue code: set' in st)
    mark = asked(m, 'echo x >/etc/hv3.txt'); three(m); time.sleep(0.4); shot(m, 't-word-again'); m.type(PW2 + '\n'); yes(m, mark); ok('allowed with the new password', True, speed(m, mark)); time.sleep(1)
    m.type('echo gurkensalat\n'); time.sleep(1); ok('control: something typed to kurono is found in its memory', open(m.ram, 'rb').read().find(b'gurkensalat') >= 0)
    key = inside(m, symbol('_ZL5g_key'), 32); ok('the test found the key inside the hypervisor', any(key))
    scan(m, d, [('the password', PW2), ('the word', WORD), ('the key', key), ('the rescue code', code), ('the code without spaces', code.replace(' ', ''))], 'memory:')
    m.kill(); disk_scan(d, [('the password', PW2.encode()), ('the word', WORD.encode()), ('the key', key), ('the rescue code', code.encode()), ('the code without spaces', code.replace(' ', '').encode())])
    # the same disk in another pc: another tpm
    flag(d, KEEP + 'kurono.gui.run=ver'); m = start(d, Tpm(d + '/tpm2')); st = status(m); ok('another security chip: no word', 'Word: none' in st, re.findall(r'the kept word does not open.*', m.text())[0][:60] if 'does not open' in m.text() else ''); m.kill()
    flag(d, KEEP + 'kurono.gui.run=ver'); m = start(d); st = status(m); ok('no security chip: no word, and it says where the key lies', 'Word: none' in st and 'no security chip' in st)
    return d, m
def disk_scan(d, secrets):
    raw = open(d + '/disk.qcow2', 'rb').read(); v = open(d + '/vars', 'rb').read()
    for n, s in secrets:
        ok('disk: %s is nowhere on it' % n, raw.find(s) < 0 and raw.find(b''.join(bytes([x, 0]) for x in s)) < 0); ok('firmware variables: %s is not in them' % n, v.find(s) < 0)

def quick():
    """the tiles alone, with a tpm"""
    d = disk('quick', KEEP); t = Tpm(d + '/tpm'); m = start(d, t); status(m); code = tiles(m); ok('the tiles', bool(code)); print(status(m)[-400:]); print([l for l in lines(m)][-8:]); return d, m

def big():
    """a question at 2560x1600, for the eye and the clock"""
    d = disk('big', KEEP); m = start(d, Tpm(d + '/tpm'), res='2560x1600'); m.type('hyper word\n'); time.sleep(2.5); shot(m, 'big-word'); m.type(WORD); time.sleep(0.3); m.type('\n'); time.sleep(0.4); m.type('\n'); time.sleep(1.8); shot(m, 'big-code'); m.type('\n'); time.sleep(1.8); shot(m, 'big-spares'); m.type('\n'); m.expect(r'9 = not possible: \d', 20)
    print('   ', ' '.join(re.findall(r'(?:0\.01 ms for a picture|pictures a second): \d+', m.text()))); time.sleep(2)
    for i in range(5):
        mark = m.mark(); m.type("sh -c 'echo x >/etc/b%d.txt'\n" % i); tile(m); time.sleep(0.8 if not i else 0.3); shot(m, 'big-asked') if not i else None; three(m); time.sleep(0.35)
        if not i: time.sleep(0.9); m.type('Birne-74'); time.sleep(0.2); shot(m, 'big-answer'); m.type('31\n'); time.sleep(1); shot(m, 'big-wrong')
        m.type(PW + '\n'); yes(m, mark); print('   ', speed(m, mark)); time.sleep(1)
    three(m); time.sleep(1.2); shot(m, 'big-nobody'); m.key('esc'); time.sleep(1)
    ok('at 2560x1600', True); return d, m

def later():
    """the tiles put off; then the first start after that"""
    d = disk('later', KEEP); m = start(d); tiles(m, 'later'); ok('kurono hears "later"', bool(m.wait(r'7 = set, 8 = later, 9 = not possible: 8', 10)))
    ok('no word is there', 'Word: none' in status(m)); mark = asked(m, 'echo x >/etc/hv4.txt'); three(m); time.sleep(0.3); shot(m, 'l-noword'); m.type(PW + '\n'); yes(m, mark); ok('questions work without a word', True); return d, m

def many():
    """two hundred in a row in the real system, all allowed; then the clocks and the log"""
    d = disk('many', KEEP); m = start(d); m.type('n=0; for i in $(seq 1 200); do echo $i >/etc/many.txt && n=$((n+1)); sleep 15.2; done; k echo all $n\n') if False else None
    # every approval holds 15 s for the same program, so each question comes from a fresh one
    m.type("for i in $(seq 1 200); do sh -c 'echo x >/etc/m$0.txt' $i; done; k echo $(ls /etc/m*.txt | wc -l) files\n"); n = 0; t0 = time.time()
    while n < 200 and time.time() - t0 < 900:
        if not tile(m, 10): break
        three(m); time.sleep(0.05); m.type(PW + '\n'); n += 1; tile(m, 4, False)
    ok('200 questions in a row, all answered', bool(m.wait(r'@@200 files', 30)), '%d tiles, %d s' % (n, time.time() - t0))
    v = [int(x) for x in re.findall(r'first picture (\d+)', m.text())]; w = [int(x) for x in re.findall(r'the whole tile (\d+)', m.text())]; g = [int(x) for x in re.findall(r'to going on (\d+)', m.text())]
    if v: ok('first picture under 100 ms every time', sorted(v)[-1] < 1000, 'ms: first picture median %.1f worst %.1f, whole tile %.1f / %.1f, answer to going on %.1f / %.1f' % tuple(f / 10 for l in (v, w, g) for f in (sorted(l)[len(l) // 2], max(l))))
    ok('no watchdog and no stolen lock', not re.search(r'HARD steal|softlockup|HUNG|kurono died', m.text())); shot(m, 'many-after'); return d, m

def two():
    """two programs ask at the same moment: one after the other"""
    d = disk('two', KEEP); m = start(d); mark = m.mark()
    m.type("(sh -c 'echo a >/etc/w1.txt'; k echo one) & (sh -c 'echo b >/etc/w2.txt'; k echo other) &\n")
    for i in range(2):
        ok('question %d' % (i + 1), tile(m, 10)); time.sleep(0.3); shot(m, 'two-%d' % i); answer(m, PW); tile(m, 5, False)
    ok('both are through', bool(m.wait(r'@@one', 15, mark)) and bool(m.wait(r'@@other', 15, mark)) and len(re.findall('admin. approved', m.text()[mark:])) == 2); return d, m

def crash():
    """kurono dies while a question stands, as far as it can: an nmi of the board, and a panic that is due at that moment"""
    d = disk('crash', KEEP); m = start(d); mark = asked(m, 'echo x >/etc/c1.txt'); three(m); m.type('Birne-half-typed')
    m.cmd('inject-nmi'); time.sleep(1); shot(m, 'crash-nmi'); there = tile(m, 1); ok('the question stays when an nmi comes', there)
    for _ in range(20): m.key('backspace')
    m.type(PW + '\n'); r = m.wait(r'\[admin\] approved|kurono died|PANIC', 10, mark); print('    afterwards:', r and r.group(0)); time.sleep(6); shot(m, 'crash-after')
    from ask_test import codes
    ram = open(m.ram, 'rb').read(); ok('what was typed is nowhere, whatever happened', ram.find(b'Birne-half-typed') < 0 and ram.find(bytes(codes('birne-half-typed'))) < 0); m.kill(); return None

def usb():
    """a usb keyboard only: kurono's own prompt, and it says so"""
    globals()['with_usb'] = True
    try:
        d = disk('usb', KEEP); m = start(d); mark = m.mark(); m.type('echo x >/etc/u1.txt\n'); ok('kurono asks itself', bool(m.wait(r'KSA: prompt up', 15, mark))); time.sleep(1); shot(m, 'usb-own')
        three(m); time.sleep(0.5); ok('and the three keys of a usb keyboard do not reach the hypervisor', not tile(m, 1)); m.key('esc'); ok('it can be answered as always', bool(m.wait(r'\[admin\] denied', 10, mark)))
    finally: globals()['with_usb'] = False
    return d, m

def load():
    """sound playing, a file written over and over, and ten questions: what was written is right, the sound goes on"""
    import array, math, wave
    os.makedirs(OUT + '/m', exist_ok=True); f = wave.open(OUT + '/m/tone.wav', 'wb'); f.setparams((2, 2, 48000, 0, 'NONE', '')); f.writeframes(array.array('h', [int(9000 * math.sin(i * 2 * math.pi * 440 / 48000)) for i in range(48000 * 90) for _ in (0, 1)]).tobytes()); f.close()
    hyper = not os.environ.get('NOHYPER'); d = disk('load', ('kurono.hyper=1 ' if hyper else '') + 'kurono.kui.open=mediaplayer')
    with klib.fatmount(d + '/disk.qcow2') as mnt: os.makedirs(mnt + '/MEDIA', exist_ok=True); [shutil.copyfile('$HOME/kw/fast/media/a5_song.mp3', mnt + '/MEDIA/a%d.mp3' % i) for i in range(1, 9)]; shutil.copyfile(TREE + '/tools/ktest/data/clip.mp4', mnt + '/MEDIA/b1.mp4')
    m = start(d, wait=False, wav=d + '/sound.wav'); m.expect(r'\[GUIProcess\] online', 90); time.sleep(12); shot(m, 'load-player'); m.key('ret', hold=0.05); play = m.wait(r'\[media\] play [^\n]*', 8); ok('something plays', bool(play), play and play.group(0)[:90])
    class T: note = ''
    def heard():
        a = array.array('h', open(d + '/sound.wav', 'rb').read()[44:][:200000000 & ~1]); return [any(abs(v) > 300 for v in a[i:i + 9600:7]) for i in range(0, len(a), 9600)]
    m.open_terminal(T); time.sleep(3); mark = m.mark(); m.type('k(){ "$@" 2>&1|sed s/^/@@/ >/dev/kmsg; }\nk echo ready\n'); m.expect(r'@@ready', 20, after=mark); h0 = heard(); print('    sound before: %.0f s recorded, loud tenths %d of %d' % (len(h0) / 10, sum(h0), len(h0)))
    m.type("(for i in $(seq 1 60); do head -c 1500000 /dev/urandom | tee /home/user/f$i | sha256sum | sed s/-/f$i/; done > /home/user/sums; k echo written) &\nclear\n"); time.sleep(2); t0 = time.time()
    for i in range(10 if hyper else 0): mark2 = asked(m, "sh -c 'echo x >/etc/l%d.txt'" % i); answer(m, PW); yes(m, mark2); time.sleep(0.6)
    if not hyper: time.sleep(20)
    h1 = heard(); print('    ten questions in %d s, sound meanwhile: loud tenths %d of %d' % (time.time() - t0, sum(h1[len(h0):]), len(h1) - len(h0))); shot(m, 'load-after'); time.sleep(5); h2 = heard(); ok('the sound goes on afterwards', sum(h2[len(h1):]) > 20, 'loud tenths in the next 5 s: %d of %d' % (sum(h2[len(h1):]), len(h2) - len(h1)))
    ok('the writing came to its end', bool(m.wait(r'@@written', 120, mark))); mark = m.mark()
    m.type('cd /home/user; k sh -c "sha256sum -c sums | grep -c OK"\n'); r = m.wait(r'@@(\d+)', 60, mark); ok('all 60 files are what was written', bool(r) and r.group(1) == '60', r and r.group(1))
    return d, m

def video():
    """a video plays in firefox; ten questions over it, asked from behind"""
    web()
    for f in os.listdir(TREE + '/tools/ktest/web'): shutil.copyfile(TREE + '/tools/ktest/web/' + f, OUT + '/web/' + f)
    page = open(OUT + '/web/video.html').read().replace('v.play()', 'v.loop = true; v.play()'); open(OUT + '/web/video.html', 'w').write(page)
    d = disk('video', KEEP + 'kurono.fftrace=1 kurono.gui.run=firefox+http://10.0.2.100:%d/video.html' % klib.WEB, klib.roomy_disk)
    m = start(d, wait=False, wav=d + '/sound.wav'); m.expect(r'\[wl\] title [^\n]*kvideo', 150, 'firefox did not open the page'); time.sleep(8)
    def played(): r = re.findall(r'kvideo can=\d+ mse=\d t=([\d.]+) shown=(\d+) of=(\d+) size=(\d+) end=(\d) err=(\d)', m.text()); return (int(r[-1][1]), int(r[-1][2]), int(r[-1][5])) if r else (0, 0, -1)
    def moves(): a = m.region(*box); time.sleep(0.3); b = m.region(*box); return sum(1 for i in range(0, len(a), 3) if a[i:i + 3] != b[i:i + 3])
    shot(m, 'video-1')
    # firefox came out of one of the two terminals in the dock, which one changes: the one that answers
    def free():
        for x in (832, 890, 778, 890, 832):
            m.click(x, 760); time.sleep(2); mark = m.mark(); m.type('echo @@here >/dev/kmsg\n')
            if m.wait(r'@@here', 5, mark): return
        raise klib.Bad('no terminal answers')
    free(); shot(m, 'video-2')
    m.type("for i in 0 1 2 3 4 5 6 7 8 9; do sleep 4; sh -c 'echo x >/etc/v$0.txt' $i; done\n"); m.click(1100, 650); time.sleep(1); box = (0, 200, 640, 556); print('    pixels that move in 0.3 s:', moves()); p0 = played()
    for i in range(10):
        n0 = played(); ok('question %d' % i, tile(m, 15)); time.sleep(1.0); still = moves(); shot(m, 'video-3') if i == 3 else None; three(m); time.sleep(0.4); m.type(PW + '\n'); tile(m, 5, False); time.sleep(1.8); n1 = played()
        ok('the video stood still and goes on', still < 2000 and n1[0] > n0[0] and n1[2] == 0, 'shown %d -> %d, moving pixels while asked %d' % (n0[0], n1[0], still))
    time.sleep(4); p1 = played(); ok('it plays without an error', p1[2] == 0 and p1[0] > p0[0], 'pictures shown %d of %d since the first question' % (p1[0] - p0[0], p1[1] - p0[1])); shot(m, 'video-4')
    ok('firefox did not die', not re.search(r'exit 139|\[usrflt\]', m.text())); free(); mark = m.mark(); m.type('k(){ "$@" 2>&1|sed s/^/@@/ >/dev/kmsg; }\nk sh -c "ls /etc/v?.txt | wc -l"\n'); r = m.wait(r'@@(\d+)', 15, mark); ok('all ten were allowed', bool(r) and r.group(1) == '10', r and r.group(1))
    return d, m

def change():
    """Ctrl+Alt+Del with nothing asked, F3: another word. it takes all of the screen, kurono has to draw its desktop again"""
    d = disk('change', KEEP); m = start(d, Tpm(d + '/tpm')); status(m); tiles(m); m.type('clear\n'); time.sleep(2); box = (0, 40, 1280, 700); a = m.region(*box)
    three(m); ok('the panel is there', tile(m)); time.sleep(0.4); shot(m, 'c-nobody'); m.key('f3'); time.sleep(0.8); shot(m, 'c-old'); m.type('wrong\n'); time.sleep(0.9); shot(m, 'c-wrong'); m.type(PW + '\n'); time.sleep(2.2); shot(m, 'c-word')
    m.type('teapot orbit'); time.sleep(0.3); m.type('\n'); time.sleep(0.4); m.type('\n'); time.sleep(1.8); code = seen_code(m); ok('a new rescue code was shown', bool(code)); m.type('\n'); time.sleep(1.8); m.type('\n'); time.sleep(6)
    c = m.region(*box); n = sum(1 for i in range(0, len(a), 3) if a[i:i + 3] != c[i:i + 3]); shot(m, 'c-after'); ok('the desktop is drawn again', n < 400, '%d pixels differ' % n)
    mark = asked(m, "sh -c 'echo x >/etc/c1.txt'"); three(m); time.sleep(0.9); shot(m, 'c-new-word'); ok('the new word is in there, the old one is gone', inside(m, 0, own(m)[1]).find(b'teapot orbit') >= 0 and inside(m, 0, own(m)[1]).find(WORD.encode()) < 0); m.type(PW + '\n'); yes(m, mark)
    return d, m

def driver():
    """a driver container runs while questions come"""
    global extra
    d = disk('driver', KEEP + 'kurono.kld=auto kurono.kld.take=8086:10d3'); more = ['-device', 'e1000e,netdev=n1', '-netdev', 'user,id=n1']
    class E:
        def args(self): return more
    m = start(d, E()); time.sleep(10); k = [l for l in m.text().split('\n') if 'kld-auto' in l or 'kldnet' in l.lower()][-4:]; print('\n'.join('    ' + l[:150] for l in k))
    for i in range(5): mark = asked(m, "sh -c 'echo x >/etc/d%d.txt'" % i); answer(m, PW); yes(m, mark); time.sleep(0.5)
    ok('five questions beside a running container', True); time.sleep(5); t = m.text()[mark:]; ok('it did not die of it', not re.search(r'(kldnet|kld-auto)[^\n]*(killed|crash|exited|died|DOWN|restart)', t), str(re.findall(r'(?:kldnet|kld-auto)[^\n]*', t)[-3:])); return d, m

def firstboot():
    """the setup's second half on a fresh disk: the account is made, then the tiles come, then it goes on"""
    d = disk('firstboot', 'kurono.hyper=1 kurono.installer.auto=1 kurono.setup.firstboot=test kurono.ownlinux=0')
    with klib.fatmount(d + '/disk.qcow2') as mnt:
        open(mnt + '/SETUP.CFG', 'wb').write(b'# kurono setup (system/setup_state.cpp)\nv=1\nstate=pending\nfw=0\n'.ljust(4096, b'\0'))
        kfs = [x for x in os.listdir(mnt) if x.upper() == 'KURONO.KFS']; n = os.path.getsize(mnt + '/' + kfs[0]); f = open(mnt + '/' + kfs[0], 'r+b'); f.write(b'\0' * (4 << 20)); f.close()     # an empty store: no account
    m = start(d, Tpm(d + '/tpm'), wait=False); m.expect(r'first boot: the setup opens', 90, 'the setup did not open'); t0 = time.time()
    def white():        # the ground of the tiles, out to the corners
        w, h, rgb = m.screen(); return all(min(rgb[(y * w + x) * 3:(y * w + x) * 3 + 3]) > 200 for x in (4, w - 5) for y in (4, h - 5))
    while time.time() - t0 < 420 and not white(): time.sleep(0.5)
    ok('the tiles come in the setup', white(), '%d s after its start' % (time.time() - t0)); time.sleep(1); shot(m, 'fb-word'); m.type(WORD); time.sleep(0.3); m.type('\n'); time.sleep(0.4); m.type('\n'); time.sleep(1.8); shot(m, 'fb-code'); m.type('\n'); time.sleep(1.8); m.type('\n')
    ok('kurono hears OK and nothing else', bool(m.wait(r'\[firstboot\] hypervisor: OK', 20))); ok('and the setup goes on to its end', bool(m.wait(r'\[firstboot\] all set', 120))); print('\n'.join('    ' + l[:140] for l in m.text().split('\n') if '[firstboot]' in l or '[hyper]' in l and 'seal' not in l)[-1800:]); shot(m, 'fb-end')
    return d, m
TESTS = [basic]
if __name__ == '__main__':
    for n in sys.argv[2:]:
        print('==', n, flush=True)
        try: r = globals()[n]()
        except Exception as e:
            ok(n, False, '%s: %s' % (type(e).__name__, e)); r = None
            if last:
                try: shot(last[0], 'failed-' + n)
                except Exception as x: print('no picture', x)
                last[0].kill()
        if r:
            p = r[1].panics(); ok(n + ': no panic', not p, str(p)); r[1].kill()
    print('ALL GOOD' if not bad else 'BAD: ' + '; '.join(bad)); sys.exit(bool(bad))
