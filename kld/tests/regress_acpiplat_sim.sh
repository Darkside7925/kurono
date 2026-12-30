#!/bin/bash
# poll-only power through the ACPI container, in blob mode: the saved laptop tables plus a
# scripted model of the EC's memory-mapped RAM window (kld/power/kpower.c). the simulated
# touchpad family runs beside it (one container, one ACPICA). the test checks the container's
# lines, the kernel's op 0x56 lines, the kernel's reading of /run/kld/battery ([kld-power]
# file:) and the stale detection after the container exits.
#
#   REGRESS acpiplat-sim: PASS | FAIL <reason>
#
# env: KLD_RUN (script seconds, default 140), KLD_STALE_WAIT (default 45),
#      KLD_REG_TIMEOUT, KLD_SMP, KLD_RAM_MB, KLD_SCRATCH, LINUX, KLD_EXTRA.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
KVER=$(cat "$ROOT/kld/KLD_KERNEL_VERSION")
SCRATCH_ROOT=${KLD_SCRATCH:-$HOME/kw/scratch/kld}
STAMP=$(date -u +%Y%m%d_%H%M%S)_$$
SCRATCH="$SCRATCH_ROOT/regress_acpiplat_sim_$STAMP"
LOG="$SCRATCH/serial.log"
ISO="$SCRATCH/acpiplat_$STAMP.iso"
RUN=${KLD_RUN:-140}
STALE_WAIT=${KLD_STALE_WAIT:-45}
TIMEOUT=${KLD_REG_TIMEOUT:-420}
SMP=${KLD_SMP:-4}
RAM=${KLD_RAM_MB:-2048}
NEED_KB=$((RAM * 1024 + 6 * 1024 * 1024))
QP=
cleanup() {
    if [ -n "$QP" ] && kill -0 "$QP" 2>/dev/null; then kill "$QP" 2>/dev/null; sleep 1; kill -9 "$QP" 2>/dev/null; fi
    wait 2>/dev/null
    rm -f "$ISO" "$ROOT/build/kurono.iso"
}
fail() { echo "REGRESS acpiplat-sim: FAIL $1"; [ -f "$LOG" ] && grep -a 'kld-power\|kld-acpi-events' "$LOG" | tail -30 >&2; exit 1; }
trap cleanup EXIT
if [ -z "${LINUX:-}" ]; then
    for c in "$SCRATCH_ROOT/linux-$KVER" "$ROOT/../third_party/linux-$KVER"; do
        [ -d "$c/include/linux" ] && LINUX=$c && break
    done
fi
[ -n "${LINUX:-}" ] || fail "no configured linux tree"
mkdir -p "$SCRATCH"
make -C "$ROOT/kld" driver=i2chidsim LINUX="$LINUX" -j"$(nproc)" >"$SCRATCH/build.log" 2>&1 || fail "container build (see $SCRATCH/build.log)"
cp "$ROOT/kld/build/i2chidsim/kld-i2chidsim.elf" "$ROOT/src/userprogs/kld_apitest.elf" || fail "copy container"
make -C "$ROOT/src" iso -j"$(nproc)" KURONO_KERNEL_BASE=0x14000000 KURONO_KLD_EMBED=1 \
    KURONO_EXTRA_CMDLINE="kurono.kld.iommu=0 kurono.kld=apitest kurono.kld.family=i2chidsim kurono.sched=2 kurono.kld.acpi.events=1 kurono.kld.acpi.run=$RUN ${KLD_EXTRA:-}" \
    >"$SCRATCH/iso.log" 2>&1 || fail "iso build (see $SCRATCH/iso.log)"
cp "$ROOT/build/kurono.iso" "$ISO" || fail "copy iso"
while :; do
    avail=$(awk '/^MemAvailable:/ { print $2 }' /proc/meminfo)
    [ -n "$avail" ] && [ "$avail" -ge "$NEED_KB" ] && break
    sleep 10
done
qemu-system-x86_64 -enable-kvm -cpu host -smp "$SMP" -m "${RAM}M" -machine pc -nodefaults -device VGA,addr=0x3 \
    -boot d -cdrom "$ISO" -display none -no-reboot -serial file:"$LOG" >"$SCRATCH/qemu.err" 2>&1 &
QP=$!
end=$((SECONDS + TIMEOUT))
while [ "$SECONDS" -lt "$end" ]; do
    grep -aq 'reports STALE' "$LOG" 2>/dev/null && break
    grep -aqE 'container aborting|LX_UNIMPL|\[kld-stub\]|KERNEL PANIC' "$LOG" 2>/dev/null && break
    kill -0 "$QP" 2>/dev/null || break
    sleep 2
done
sleep 3
kill "$QP" 2>/dev/null; for _ in 1 2 3 4 5 6 7 8 9 10; do kill -0 "$QP" 2>/dev/null || break; sleep 1; done; kill -9 "$QP" 2>/dev/null; wait "$QP" 2>/dev/null; QP=
[ -f "$LOG" ] || fail "no serial log"
grep -aqE 'container aborting|LX_UNIMPL|\[kld-stub\]' "$LOG" && fail "stub/abort: $(grep -a -m1 -E 'container aborting|LX_UNIMPL|\[kld-stub\]' "$LOG")"
python3 -I - "$LOG" "$ROOT/kld/tests/warn_allowlist.txt" <<'PY'
import re, sys
t = open(sys.argv[1], 'rb').read().decode('utf-8', 'replace')
L = t.splitlines()
def first(pat):
    for i, l in enumerate(L):
        if re.search(pat, l): return i
    return -1
bad = []
def need(name, ok, why=''):
    if not ok: bad.append(name + (' ' + why if why else ''))
# file contents as the KERNEL read them
files = [l.split('[kld-power] file: ', 1)[1].strip() for l in L if '[kld-power] file: ' in l]
def ent(i):
    p = files[i].split('/') if i < len(files) else []
    return (int(p[0]), p[1], int(p[2])) if len(p) == 3 and p[0].lstrip('-').isdigit() else None
dis = [f for f in files if f.startswith('72/discharging/')]
need('72/discharging', bool(dis))
if dis:
    m = int(dis[0].split('/')[2]); need('minutes 118 +-1', 117 <= m <= 119, 'got %d' % m)
chg = [f for f in files if f.startswith('72/charging/')]
need('72/charging', bool(chg))
if chg:
    m = int(chg[0].split('/')[2]); need('charging minutes 45 +-1', 44 <= m <= 46, 'got %d' % m)
need('100/full', any(f.startswith('100/full/') for f in files))
need('absent', any(f == '(absent)' for f in files))
need('unknown (garbage)', any('/unknown/' in f for f in files))
# kernel op 0x56 lines in order
ev = [l for l in L if '[kld-acpi-events]' in l]
txt = '\n'.join(ev)
need('ac 0->1 via op 0x56', re.search(r'ac -1->0', txt) is not None and re.search(r'ac 0->1', txt) is not None, txt.replace('\n', ' | ')[:300])
need('lid 0 then 1', re.search(r'lid \d->0', txt) is not None and re.search(r'lid 0->1', txt) is not None)
need('battery codes reported', 'battery' in txt)
need('reports live', first(r'\[kld-power\] reports live') >= 0)
need('stale after the container ended', first(r'\[kld-power\] reports STALE') >= 0)
need('container ran to its end', first(r'\[kld-power\] run time over') >= 0)
need('no crash', not re.search(r'KERNEL PANIC|#GP|#PF fatal|\[kldb\] write to broker mapping refused', t))
need('touchpad beside it', '[i2chidsim] C3.3 scenarios 4/4 PASS' in t)
need('no real ec port', not re.search(r'acpi port write|real port writes [1-9]', t))
# warn allowlist
keys = []
try:
    for a in open(sys.argv[2]):
        a = a.strip()
        if a and not a.startswith('#'): keys.append(a.split()[0])
except Exception: pass
w = [l for l in L if '[kld-warn]' in l and not any(k in l for k in keys)]
need('no unlisted kld-warn', not w, w[0] if w else '')
if bad:
    print('REGRESS acpiplat-sim: FAIL ' + '; '.join(bad)); sys.exit(1)
print('REGRESS acpiplat-sim: PASS files=' + ' | '.join(files))
PY
rc=$?
echo "[regress] serial log kept at $LOG" >&2
exit $rc
# end
