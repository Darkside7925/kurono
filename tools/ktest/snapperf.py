# snapperf.py [ROUNDS] [WxH] [LOOK] : what snapping costs. the same drags with it and with kurono.wm.snapanim=0, one machine
# at a time, taking turns. numbers from the kernel's own drag log (frame = render + present).
import sys, os, re, time, shutil, statistics
HERE = os.path.dirname(os.path.realpath(__file__))
sys.path.insert(0, HERE); sys.dont_write_bytecode = True
os.environ.setdefault('KTEST_HOME', '$HOME/kw/hsnap_fast')
import klib
from states import _term
ROUNDS = int(sys.argv[1]) if len(sys.argv) > 1 else 2
RES = sys.argv[2] if len(sys.argv) > 2 else '2560x1600'
THEME, MODE = (sys.argv[3] if len(sys.argv) > 3 else 'kurono:dark').split(':')
W, H = map(int, RES.split('x'))
TREE = os.path.dirname(os.path.dirname(HERE))
SCENES = tuple(os.environ.get('PERF_SCENES', 'open air,edge,along the edge,top').split(','))


def btn(m, down):
    m.cmd('input-send-event', {'events': [{'type': 'btn', 'data': {'button': 'left', 'down': down}}]})


def path(m, pts, secs):
    t0 = time.time()
    while True:
        k = (time.time() - t0) / secs * (len(pts) - 1)
        if k >= len(pts) - 1:
            m.move(*pts[-1]); return
        i = int(k); f = k - i; f = f * f * (3 - 2 * f)
        m.move(pts[i][0] + (pts[i + 1][0] - pts[i][0]) * f, pts[i][1] + (pts[i + 1][1] - pts[i][1]) * f)
        time.sleep(1 / 125)


def run(tag, flags):
    d = '%s/run/%d-perf-%s' % (klib.FAST, os.getpid(), tag)
    shutil.rmtree(d, ignore_errors=True); os.makedirs(d)
    ram, m = '/dev/shm/%d-perf.ram' % os.getpid(), None
    try:
        with klib.vm_slot():
            klib.overlay(d + '/disk.qcow2', BASE)
            with klib.fatmount(d + '/disk.qcow2') as mnt:
                klib.put_flags(mnt, TREE, 'kurono.kui.open=terminal kurono.theme=%s kurono.appearance=%s %s' % (THEME, MODE, flags + ' ' + os.environ.get('PERF_FLAGS', '')), d)
            shutil.copyfile(klib.GOLD + '/laptop.vars', d + '/vars'); klib.path5(d + '/vars')
            m = klib.Machine(d, d + '/disk.qcow2', d + '/vars', ram, res=RES)
            klib.boot_menu(m); m.expect(r'\[GUIProcess\] online', 90); _term(m); time.sleep(3)
            mark = m.mark()
            m.type('k kos app launch files; sleep 2; k kos win list\n')
            m.expect(r'(pid=\d+: @@end[\s\S]*){2}', 25, after=mark); time.sleep(2)
            g = re.search(r'@@\d+\s+\w+\s+\w*\s+(-?\d+),(-?\d+)\s+(\d+)x(\d+)\s+Files', m.text()[mark:])
            x, y, y0 = int(g[1]) + 200, int(g[2]) + 14, 44
            mark = m.mark(); mid = (W // 2, H // 2)
            moves = {
                'open air': [mid, (W * .35, H * .6), (W * .6, H * .55), mid],
                'edge': [mid, (W - 1, H // 2), (W - 1, H // 2), mid, (0, H // 2), (0, H // 2), mid, (W - 1, H // 2), (W - 1, H // 2), mid],
                'along the edge': [(W - 1, H // 2), (W - 1, 60), (W - 1, H - 60), (W - 1, 60), (W - 1, H - 60), (W - 1, H // 2), mid],
                'top': [mid, (W // 2 - 200, 60), (W // 2 + 200, 80), (W // 2 - 200, 90), (W // 2 + 200, 80), mid],
            }
            for s in SCENES:
                m.move(x, y); time.sleep(.3); btn(m, True); time.sleep(.1)
                path(m, [(x, y)] + moves[s], 8)
                path(m, [moves[s][-1], (x, y)], 1)
                btn(m, False); time.sleep(1.5)
            time.sleep(3)
            t = m.text()[mark:]
            out = re.findall(r'frames=(\d+) shown=\d+\S* frame_us p50=(\d+) p90=(\d+) p99=(\d+) max=(\d+)', t)
            kpx = re.findall(r'us/frame render=(\d+) copy_present=(\d+)[^\n]*?overlays=(\d+) kpx=(\d+)', t)
            # eight drops at the right edge, pulled off again each time: the longest frame of each landing
            land = []
            for _ in range(8):
                mark = m.mark()
                m.move(x, y); time.sleep(.3); btn(m, True); time.sleep(.1)
                path(m, [(x, y), (W - 1, H // 2)], .5); time.sleep(.5); btn(m, False); time.sleep(1.3)
                land += [int(v) for v in re.findall(r'\[wmfx\] kinds=0x0*20 [^\n]*max_us=(\d+)', m.text()[mark:])][:1]
                m.key('esc'); time.sleep(.6)
                m.move(W // 2 + 200, y0); time.sleep(.2); btn(m, True); time.sleep(.1)
                path(m, [(W // 2 + 200, y0), (x, y)], .5); btn(m, False); time.sleep(.8)
            if m.panics():
                print('PANIC', m.panics())
            return [tuple(map(int, o)) for o in out], [tuple(map(int, k)) for k in kpx], land
    finally:
        if m:
            shutil.copy(m.log, '%s/perf_%s.log' % (klib.FAST, tag)); m.kill()
        shutil.rmtree(d, ignore_errors=True)
        if os.path.exists(ram):
            os.unlink(ram)


sig = klib.build_signature(TREE); klib.use(sig); klib.housekeeping(sig)
BASE = klib.prepared_disk(TREE, sig)
R, L = {'on': [], 'off': []}, {'on': [], 'off': []}
for r in range(ROUNDS):
    for tag, fl in (('on', ''), ('off', 'kurono.wm.snapanim=0'))[:int(os.environ.get('PERF_SIDES', '2'))]:
        load = os.getloadavg()[0]
        o, k, land = run(tag, fl)
        R[tag].append(o); L[tag] += land
        for s, a, b in zip(SCENES, o, k):
            print('%-3s %-15s frames %4d  p50 %5d  p90 %5d  p99 %5d  max %6d us | render %5d present %4d overlays %4d us, %5d kpx' % (tag, s, *a, *b), flush=True)
        print('%-3s anim longest frames %s  (host load %.1f)' % (tag, land, load), flush=True)
print()
if not R['off']:
    sys.exit()
for i, s in enumerate(SCENES):
    row = []
    for q in (1, 2, 3):
        a, b = (statistics.median(o[i][q] for o in R[t] if len(o) > i) for t in ('on', 'off'))
        row.append('%s %d / %d (%+d)' % (('p50', 'p90', 'p99')[q - 1], a, b, a - b))
    print('%-15s on / off us: %s' % (s, ', '.join(row)))
    for t in ('on', 'off'):
        print('%-15s %-3s spread p50 %s  p90 %s  p99 %s' % ('', t, *([o[i][q] for o in R[t] if len(o) > i] for q in (1, 2, 3))))
for t in ('on', 'off'):
    print('landing, longest frame of each, %-3s: median %d us, %s' % (t, statistics.median(L[t]), sorted(L[t])))
