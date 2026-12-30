#!/bin/bash
# end to end: a userspace program takes drm master on the cirrus card the kurono desktop is mirrored
# onto, sets a mode with a red/green/blue pattern (what modetest -s does), and flips with an event.
# the kernel desktop must come back when that program is killed (not before) and when another one
# exits cleanly. screendumps are taken at the phase markers that dri_app test 17 prints.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
SCRATCH_ROOT=${KLD_SCRATCH:-$HOME/kw/scratch/kld/dri}
STAMP=$(date -u +%Y%m%d_%H%M%S)_$$
SCRATCH="$SCRATCH_ROOT/run_master_$STAMP"
mkdir -p "$SCRATCH"
LOG="$SCRATCH/serial.log"; MON="$SCRATCH/mon.sock"; ISO="$SCRATCH/m.iso"
SMP=${KLD_SMP:-4}; MEM=${KLD_MEM_MB:-2048}
QP=
cleanup() { [ -n "$QP" ] && kill -0 "$QP" 2>/dev/null && { kill "$QP"; sleep 1; kill -9 "$QP" 2>/dev/null; }; wait 2>/dev/null; rm -f "$ISO"; }
trap cleanup EXIT
fail() { echo "REGRESS dri_master: FAIL $1"; exit 1; }
LINUX=${LINUX:-$HOME/kw/scratch/kld/linux-6.12.99}
make -C "$ROOT/kld" driver=drmcirrus LINUX="$LINUX" -j"$(nproc)" >"$SCRATCH/build_kld.log" 2>&1 || fail "container build"
cp "$ROOT/kld/build/drmcirrus/kld-drmcirrus.elf" "$ROOT/src/userprogs/kld_drmcirrus.elf"
make -C "$ROOT/src" iso -j"$(nproc)" KURONO_KERNEL_BASE=0x14000000 KURONO_KLD_EMBED=1 \
    KURONO_EXTRA_CMDLINE="kurono.kld.iommu=0 kurono.kld=auto kurono.kld.take=1013:00b8 kurono.kld.dri=1 kurono.kld.dri.test=17 kurono.kld.display=mirror kurono.autologin=1 kurono.ptaudit=1 ${DRI_MASTER_CMD:-}" \
    >"$SCRATCH/build_iso.log" 2>&1 || fail "iso build"
cp "$ROOT/build/kurono.iso" "$ISO"
waited=0
while :; do
    avail=$(awk '/^MemAvailable:/ { print $2 }' /proc/meminfo)
    [ -n "$avail" ] && [ "$avail" -ge $((MEM * 1024 + 6 * 1024 * 1024)) ] && break
    waited=$((waited + 10)); [ "$waited" -ge 1200 ] && fail "memory"; sleep 10
done
qemu-system-x86_64 -enable-kvm -cpu host -smp "$SMP" -m "${MEM}M" -machine pc -nodefaults \
    -device VGA,id=vga0,addr=0x3 -device cirrus-vga,id=cirrus0,addr=0x4 -boot d -cdrom "$ISO" -display none -no-reboot \
    -serial file:"$LOG" -monitor unix:"$MON",server,nowait >"$SCRATCH/qemu.err" 2>&1 &
QP=$!
python3 - "$LOG" "$MON" "$SCRATCH" <<'PY'
import socket, sys, time, os
log, mon, scr = sys.argv[1:4]
def read():
    try: return open(log,'rb').read().decode('utf-8','replace')
    except: return ''
def dump(name):
    s = socket.socket(socket.AF_UNIX); s.connect(mon); s.settimeout(10); time.sleep(0.3)
    try: s.recv(65536)
    except: pass
    s.sendall(('screendump %s/%s.ppm cirrus0\n' % (scr, name)).encode()); time.sleep(1.0)
    try: s.recv(65536)
    except: pass
    s.close()
def load(name):
    with open('%s/%s.ppm' % (scr, name), 'rb') as f:
        assert f.readline().strip() == b'P6'
        w, h = map(int, f.readline().split()); f.readline()
        return w, h, f.read()
def px(img, x, y):
    w, h, d = img; i = (y * w + x) * 3
    return d[i], d[i+1], d[i+2]
def near(a, b, t=24): return all(abs(a[i]-b[i]) <= t for i in range(3))
phases = [('desktop', 3, 'A'), ('pattern', 3, 'B'), ('pattern-late', 3, 'B2'), ('killed', 4, 'C'), ('exited', 3, 'D'), ('atomic', 2, 'E'), ('atomic-exited', 3, 'F')]
deadline = time.time() + 420
done = set()
for ph, delay, name in phases:
    key = 't17 phase %s\n' % ph
    while time.time() < deadline:
        t = read()
        if ('t17 phase %s\r\n' % ph) in t or key in t: break
        if 'PANIC' in t or 'EXCEPTION' in t: print('FAIL guest crashed before phase', ph); sys.exit(1)
        time.sleep(1)
    else:
        print('FAIL phase %s never reached' % ph); sys.exit(1)
    time.sleep(delay); dump(name)
while time.time() < deadline and 't17 PASS' not in read() and 't17 FAIL' not in read(): time.sleep(1)
t = read()
ok = True
def verdict(label, cond):
    global ok
    print('[regress] %-60s %s' % (label, 'ok' if cond else 'FAILED')); ok = ok and cond
A, B, B2, C, D, E, F = [load(n) for n in ('A','B','B2','C','D','E','F')]
w, h = B[0], B[1]
def bands(img): return near(px(img, w//2, h//6), (255,0,0)) and near(px(img, w//2, h//2), (0,255,0)) and near(px(img, w//2, 5*h//6), (0,0,255))
def same(a, b):
    n = s = 0
    for y in range(0, a[1], 8):
        for x in range(0, a[0], 8):
            n += 1; s += near(px(a, x, y), px(b, x, y), 12)
    return s / n
verdict('desktop before the program is not the pattern', not bands(A))
verdict('program holds master: screen shows its red/green/blue bands', bands(B))
verdict('...and still does 5 s later (the desktop did not come back early)', bands(B2))
sab = same(A, C)
print('[regress] desktop before vs after kill -9: %.2f of the sampled pixels equal' % sab)
verdict('after kill -9 the pattern is gone', not bands(C))
verdict('after kill -9 the desktop is back (>= 0.80 of pixels as before)', sab >= 0.80)
sad = same(A, D)
print('[regress] desktop before vs after the clean exit: %.2f equal' % sad)
verdict('after a clean exit the pattern is gone and the desktop is back', (not bands(D)) and sad >= 0.80)
verdict('ATOMIC commit shows the pattern (set by the atomic ioctl, not SETCRTC)', bands(E) and 'ATOMIC commit' in t and '-> 0' in t)
saf = same(A, F)
print('[regress] desktop before vs after the atomic program exits: %.2f equal' % saf)
verdict('after the atomic program exits the desktop is back', (not bands(F)) and saf >= 0.80)
verdict('flip event delivered through poll+read (three programs)', t.count('EVENT-OK') >= 3)
verdict('SET_MASTER answered', 'modeset SET_MASTER' in t)
verdict('no EVENT-BAD', 'EVENT-BAD' not in t)
verdict('test program verdict', 't17 PASS' in t)
sys.exit(0 if ok else 1)
PY
rc=$?
grep -a 'dri-app\] \(t17\|modeset\)\|kdrm\]\|kld-warn\|PANIC' "$LOG" | head -40
[ $rc -eq 0 ] && echo "REGRESS dri_master: PASS (log $LOG)" || fail "see above (log $LOG)"
