# snapfilm.py OUT "LOOK ..." [SCENES] [WxH] : boot with slowed window motion, snap windows about and keep every frame as a
# full size png in OUT/<look>/. LOOK is theme:mode (kurono:dark, press:light ...). SCENES is some of edge,strip,run.
import sys, os, re, time, shutil, threading
HERE = os.path.dirname(os.path.realpath(__file__))
sys.path.insert(0, HERE); sys.dont_write_bytecode = True
os.environ.setdefault('KTEST_HOME', '$HOME/kw/hsnap_fast')
import klib
from states import _term
from PIL import Image
OUT, LOOKS = sys.argv[1], sys.argv[2].split()
SCENES = (sys.argv[3] if len(sys.argv) > 3 else 'edge,strip').split(',')
RES = sys.argv[4] if len(sys.argv) > 4 else '1280x800'
SLOW = int(os.environ.get('SLOWMO', '6'))
W, H = map(int, RES.split('x'))
TREE = os.path.dirname(os.path.dirname(HERE))


class Film:
    def __init__(self, m, out):
        self.m, self.out, self.n = m, out, 0
        os.makedirs(out, exist_ok=True)

    def shoot(self, tag, count, gap=0.0):
        """count frames that differ from the one before, or what 2.5 seconds bring"""
        got, end = [], time.time() + 2.5
        while len(got) < count and time.time() < end:
            t = time.time()
            w, h, rgb = self.m.screen()
            if not got or rgb != got[-1][3]:
                got.append((t, w, h, rgb))
                time.sleep(gap)
        for old in os.listdir(self.out):
            if old.startswith(tag + '_'):
                os.unlink(self.out + '/' + old)
        for i, (t, w, h, rgb) in enumerate(got):
            Image.frombytes('RGB', (w, h), rgb).save('%s/%s_%02d.png' % (self.out, tag, i), compress_level=1)
        return [round(1000 * (g[0] - got[0][0])) for g in got]


def windows(m, mark):
    return [dict(id=int(a), x=int(b), y=int(c), w=int(d), h=int(e), t=t.strip()) for a, b, c, d, e, t in
            re.findall(r'@@(\d+)\s+\w+\s+\w*\s+(-?\d+),(-?\d+)\s+(\d+)x(\d+)([^\n@]*)', m.text()[mark:])]


def btn(m, down):
    m.cmd('input-send-event', {'events': [{'type': 'btn', 'data': {'button': 'left', 'down': down}}]})


def glide(m, a, b, steps=8, gap=0.012):
    for i in range(1, steps + 1):
        m.move(a[0] + (b[0] - a[0]) * i / steps, a[1] + (b[1] - a[1]) * i / steps)
        time.sleep(gap)


def grip(win, theme):
    if theme == 'signal':
        return win['x'] + 20, win['y'] + win['h'] - 60
    return win['x'] + (60 if theme == 'press' else 200), win['y'] + 14


def one(look, sig, base):
    theme, mode = look.split(':')
    d = '%s/run/%d-film-%s-%s' % (klib.FAST, os.getpid(), theme, mode)
    shutil.rmtree(d, ignore_errors=True); os.makedirs(d)
    ram = '/dev/shm/%d-%s-%s.ram' % (os.getpid(), theme, mode)
    m = None
    try:
        with klib.vm_slot():
            klib.overlay(d + '/disk.qcow2', base)
            with klib.fatmount(d + '/disk.qcow2') as mnt:
                klib.put_flags(mnt, TREE, 'kurono.kui.open=terminal kurono.theme=%s kurono.appearance=%s kurono.wm.slowmo=%d %s' %
                               (theme, mode, SLOW, os.environ.get('FILM_FLAGS', '')), d)
            shutil.copyfile(klib.GOLD + '/laptop.vars', d + '/vars'); klib.path5(d + '/vars')
            m = klib.Machine(d, d + '/disk.qcow2', d + '/vars', ram, res=RES)
            klib.boot_menu(m)
            m.expect(r'\[GUIProcess\] online', 90)
            _term(m); time.sleep(3)
            mark = m.mark()
            m.type('k kos app launch files; sleep 2; k kos app launch calculator; sleep 2; k kos win list\n')
            m.expect(r'(pid=\d+: @@end[\s\S]*){3}', 25, 'no window list', after=mark)
            ws = windows(m, mark); time.sleep(2)
            print(look, ws, flush=True)
            film = Film(m, '%s/%s_%s' % (OUT, theme, mode))
            term = next(w for w in ws if 'Files' in w['t'])
            g = grip(term, theme)
            m.click(*g); time.sleep(2.5)
            # on a loaded PC a press can get lost: does the window follow at all
            for _ in range(6):
                a = m.screen()[2]
                m.move(*g); time.sleep(0.2); btn(m, True); time.sleep(0.1); glide(m, g, (g[0] + 60, g[1] + 60)); time.sleep(0.6)
                b = m.screen()[2]
                glide(m, (g[0] + 60, g[1] + 60), g); time.sleep(0.4); btn(m, False); time.sleep(0.8)
                if sum(1 for i in range(0, len(a), 3001) if a[i] != b[i]) > 60:
                    break
            for sc in SCENES:
                if sc != 'strip':
                    m.move(*g); time.sleep(0.1); btn(m, True); time.sleep(0.05)
                if sc == 'edge':
                    glide(m, g, (W - 1, 330 * H // 800))
                    print(look, 'touch', film.shoot('a_grow', 26), flush=True)
                    glide(m, (W - 1, 330 * H // 800), (W - 1, H - 40), 5)
                    print(look, 'run', film.shoot('b_quarter', 14, 0.02), flush=True)
                    glide(m, (W - 1, H - 40), (W - 1, 330 * H // 800), 5); time.sleep(1.2)
                    btn(m, False)
                    print(look, 'drop', film.shoot('c_drop', 30, 0.02), flush=True)
                    print(look, 'offer', film.shoot('d_offer', 24, 0.04), flush=True)
                    m.move(W * 0.25, H * 0.33); time.sleep(0.8); film.shoot('e_hover', 2)
                    m.click(W * 0.25, H * 0.33)
                    film.shoot('f_pick', 24, 0.03); time.sleep(3); film.shoot('g_done', 1)
                    m.key('esc'); time.sleep(1)
                    g = (W // 2 + (62 if theme == 'signal' else 60 if theme == 'press' else 200), H - 160 if theme == 'signal' else 60 if theme == 'still' else 14 if theme == 'observatory' else 46)
                if sc == 'strip':
                    top = 0 if theme == 'observatory' else 30
                    m.click(*g); time.sleep(1); m.move(*g); btn(m, True); time.sleep(0.05)
                    glide(m, g, (W // 2 - 60, 190), 10); time.sleep(0.15)
                    film.shoot('h_handle', 12, 0.02)
                    glide(m, (W // 2 - 60, 190), (W // 2 - 60, top + 30), 6)
                    film.shoot('i_open', 26, 0.02)
                    glide(m, (W // 2 - 60, top + 30), (W // 2 + 110, top + 40), 8)
                    film.shoot('j_cells', 24, 0.02); time.sleep(1)
                    film.shoot('k_rest', 1)
                    btn(m, False)
                    film.shoot('l_drop', 26, 0.03); time.sleep(3); film.shoot('m_done', 1)
                    m.key('esc'); time.sleep(1)
                if sc in ('leave', 'wander'):
                    if sc == 'wander':        # every zone and cell once, for the pixel checker
                        at = g
                        for p in ((0, 400), (0, 60), (0, 500), (0, H - 40), (W // 2, 400), (W - 1, 300), (W - 1, H - 30), (W // 2 - 220, 60), (W // 2 - 90, 70), (W // 2 + 60, 60), (W // 2 + 200, 80), (W // 2, 420), (W // 2, 0), (W // 2, 420)):
                            glide(m, at, p, 30, 0.02); at = p; time.sleep(0.9)
                        btn(m, False); time.sleep(1); continue
                    glide(m, g, (0, 400)); time.sleep(1.5)
                    glide(m, (0, 400), (W // 2, 420), 10); film.shoot('n_leave', 24, 0.02); btn(m, False); time.sleep(2)
            shutil.copy(m.log, '%s/%s_%s.log' % (OUT, theme, mode))
            wrong = re.findall(r'\[scissor\] verify MISMATCH[^\n]*', m.text()[mark:])
            print(look, 'panics', m.panics()[:2], 'checked, wrong', re.findall(r'verify: (\d+) frames equal to a full repaint, (\d+) differ', m.text())[-1:], wrong[:6], flush=True)
    except Exception as e:
        print(look, 'FAILED', type(e).__name__, e, flush=True)
        if m:
            shutil.copy(m.log, '%s/%s_%s.log' % (OUT, theme, mode))
    finally:
        if m:
            m.kill()
        shutil.rmtree(d, ignore_errors=True)
        if os.path.exists(ram):
            os.unlink(ram)


os.makedirs(OUT, exist_ok=True)
sig = klib.build_signature(TREE); klib.use(sig); klib.housekeeping(sig)
base = klib.prepared_disk(TREE, sig)
gate = threading.Semaphore(int(os.environ.get('FILM_JOBS', '2')))
def go(l):
    with gate:
        one(l, sig, base)
ts = [threading.Thread(target=go, args=(l,)) for l in LOOKS]
[t.start() for t in ts]; [t.join() for t in ts]
