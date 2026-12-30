# kwork_ktest.py [NAME...|--list]: ktest inside Kurono, for `kwork test`. the tests and their states are the ones
# tools/ktest/ktest runs on QEMU; here one guest is started per state and used by that state's tests one after the
# other (there is no frozen start to go back to). a test that fails is run once more in a fresh guest, so a mess
# left by the test before it is never counted.
import os, re, sys, time, shutil, runpy, importlib.util
HERE = os.path.dirname(os.path.realpath(__file__))
sys.path.insert(0, HERE)
import klib
import kmachine as km
from klib import Bad, NotRun
from states import STATES
from importlib.machinery import SourceFileLoader

TREE = os.environ['KWORK_TREE']
OUT = os.environ['KTEST_HOME']
# what this guest does not have yet, by state: said, never counted as ok
CANNOT = {'swap': 'net', 'swapnet': 'net', 'swapwifi': 'net', 'swaptouch': 'net', 'ff': 'firefox', 'ffin': 'firefox', 'ffclip': 'firefox', 'ffvideo': 'firefox'}
WHY = {'net': 'needs a network, or a card this guest has not', 'firefox': 'needs Firefox and a network in the guest', 'files': 'needs folders on the test disk', 'ext4': 'needs an ext4 partition on the test disk',
       'host': 'a host program (sanitizers, or the compiler of the PC)', 'sound': 'needs a sound card in the guest'}


def why_not(name, mod):
    s = getattr(mod, 'STATE', None)
    if name == 'claude':
        return 'Claude and its login are never given to a test guest'
    if s is None:
        return WHY['firefox'] if name == 'firefox_start' else WHY['host']
    if s in CANNOT:
        return WHY[CANNOT[s]]
    if s == 'ext4':
        return WHY['ext4']
    if any('/' in dst for _, dst in STATES[s].get('files', [])):
        return WHY['files']
    if getattr(mod, 'WAV', False):
        return WHY['sound']
    return None


class Ctx:
    def __init__(self, d, m):
        self.tree, self.dir, self.state, self.m, self.note = TREE, d, OUT, m, ''

    def cold(self):
        self.m = km.cold(self.m)
        return self.m


def say(done, total, text):
    km.shell('vm work say 4 %d %d %s' % (done, total, re.sub(r'[^A-Za-z0-9 ._,:-]', ' ', text)[:80]))


def windows():
    out, _rc = km.work('do 1 0 in=%s t=20' % put('kos win list'))
    return re.findall(r'^\s*(\d+)\s+(?:normal|min|max|full)', out, re.M)


def tidy(m):
    """close what the last test opened, give the state's own window the keys again; False: it closed that one"""
    for _ in range(3):
        have = windows()
        if [i for i in m.own if i not in have]:
            return False
        extra = [i for i in have if i not in m.own]
        if not extra:
            break
        for i in extra:
            km.work('do 1 0 in=%s t=20' % put('kos win close ' + i))
        time.sleep(0.5)
    for i in m.own:
        km.work('do 1 0 in=%s t=20' % put('kos win focus ' + i))
    m.move(640, 700)
    time.sleep(0.3)
    return True


def put(line):
    p = km.TMP + '/line'
    open(p, 'w').write(line)
    return p


def begin(s, d):
    st = STATES[s]
    boot = km.start(TREE, st.get('flags', ''))
    m = km.Guest(d)
    if 'setup' in st:
        st['setup'](m)
    time.sleep(st.get('settle', 4))
    m.own = windows()
    shutil.copyfile(km.LOG, OUT + '/boot.log')      # what a test reads as its state's start
    return m, boot


def one(name, mod, fn, m, d):
    t = Ctx(d, m)
    mark = m.mark()
    t0 = time.time()
    try:
        fn(t)
        bad = [l[:160] for l in t.m.text()[mark if t.m is m else 0:].split('\n') if re.search(klib.PANIC, l)]
        if bad:
            raise Bad('the log says: ' + bad[0])
        v, note = 'ok', t.note
    except NotRun as e:
        v, note = 'NOT RUN', str(e)
    except Bad as e:
        v, note = 'BAD', str(e)
    except Exception as e:
        v, note = 'BAD', '%s: %s' % (type(e).__name__, e)
    return v, note.strip(), time.time() - t0, t.m


def main():
    kt = SourceFileLoader('ktest_main', HERE + '/ktest').load_module()
    tests = kt.load()
    args = [a for a in sys.argv[1:] if not a.startswith('-')]
    if '--list' in sys.argv:
        for n, (mod, fn) in tests.items():
            print('%-18s %s' % (n, why_not(n, mod) and '(not here: %s)' % why_not(n, mod) or (fn.__doc__ or '').strip().split('\n')[0]))
        return 0
    wrong = [a for a in args if a not in tests]
    if wrong:
        print('no such test: %s (kwork test --list)' % ' '.join(wrong))
        return 2
    names = args or [n for n, (mod, _) in tests.items() if not getattr(mod, 'HUNT_ONLY', False)]
    shutil.rmtree(OUT, ignore_errors=True)
    os.makedirs(OUT)
    res = {}
    for n in names:
        w = why_not(n, tests[n][0])
        if w:
            res[n] = ('NOT RUN', w, 0.0)
    run = [n for n in names if n not in res]
    run.sort(key=lambda n: (tests[n][0].STATE, names.index(n)))
    T0, now, m, boots, i = time.time(), None, None, [], 0
    # how slow this machine is against the one the time limits were written on: a tight loop in the guest's shell
    for n in run:
        mod, fn = tests[n]
        s, d = mod.STATE, OUT + '/' + n
        os.makedirs(d)
        say(i, len(run), n)
        try:
            for attempt in (1, 2):
                if now != s or m is None or m.p.poll() is not None:
                    m, b = begin(s, d)
                    now = s
                    boots.append(b)
                    km.set_slow(max(1.0, min(8.0, b / 8.0)))
                v, note, secs, m2 = one(n, mod, fn, m, d)
                if v == 'ok':
                    m = m2
                    if attempt == 2:
                        note = ('failed after the tests before it (%s), ok in a fresh guest. %s' % (first, note)).strip()
                    # a start of its own disk (t.cold) is another machine: its windows are not known
                    if not hasattr(m, 'own') or not tidy(m):
                        now = None
                    break
                m2.snap('screen%d' % attempt)
                shutil.copyfile(km.LOG, d + '/guest%d.log' % attempt)
                dead = m2.p.poll() is not None
                now, first = None, note      # what it left behind is not for the next one
                if dead:
                    note = 'the guest died: %s; %s' % (km.state().get('end'), note)
                if v == 'NOT RUN' or attempt == 2:
                    break
        except (NotRun, Bad) as e:      # the guest or the state's setup, not the test
            v, note, secs, now = 'NOT RUN', str(e), 0.0, None
        res[n] = (v, note, secs)
        i += 1
        if v != 'ok':
            print('%-8s %-18s %5.1f s  %s' % (v, n, secs, note[:300]), flush=True)
            print('         %s/screen*.png guest*.log' % d, flush=True)
        else:
            print('ok       %-18s %5.1f s  %s' % (n, secs, note[:160]), flush=True)
    ok = sum(r[0] == 'ok' for r in res.values())
    bad = [n for n, r in res.items() if r[0] == 'BAD']
    nr = [n for n, r in res.items() if r[0] == 'NOT RUN']
    last = '%d ok, %d bad, %d not run of %d' % (ok, len(bad), len(nr), len(res))
    say(len(run), len(run), last)
    open(OUT + '/last', 'w').write(last + '\n')
    if nr:
        by = {}
        for n in nr:
            by.setdefault(res[n][1][:120], []).append(n)
        for w, ns in by.items():
            print('not run: %s: %s' % (w, ' '.join(ns)))
    print('%s | %d starts, %.0f s each, %.0f s in all' % (last, len(boots), sum(boots) / max(1, len(boots)), time.time() - T0))
    if not bad and ok:
        open(TREE + '/build/kwork.tested', 'w').write('%s %s\n' % (time.strftime('%Y-%m-%d %H:%M:%S'), last))
    if bad:
        print('bad: ' + ' '.join(bad))
        return 1
    return 0 if ok else 3


if __name__ == '__main__':
    try:
        sys.exit(main())
    except km.StoppedByOwner:
        sys.exit(130)
