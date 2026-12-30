#!/bin/bash
# the touchpad end to end in qemu: the simulated i2c hid pad plays finger tracks through
# the real drivers (i2c-designware, i2c-hid, hid-multitouch), the kernel and a wayland
# test client. needs /dev/kvm, OVMF, a configured linux tree and the i2chidsim acpi blob
# (kld/build/i2chidsim/acpi_blob, or ACPI_TABLES=). about three minutes.
#   bash tools/touchpad/e2e.sh [OUTDIR]     ends with TPE2E PASS or FAIL
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
OUT=${1:-/tmp/tpe2e}
LINUX=${LINUX:-$ROOT/third_party/linux-$(cat "$ROOT/kld/KLD_KERNEL_VERSION")}
exec 9>$HOME/kw/smbuild.lock 2>/dev/null && flock 9
export CCACHE_DIR=${CCACHE_DIR:-$HOME/kw/ccache} PATH=/usr/lib/ccache:$PATH
mkdir -p "$OUT"
cd "$ROOT" || exit 1
fail() { echo "TPE2E FAIL $1"; exit 1; }
cp src/userprogs/wl_shm_test.elf "$OUT/wl_shm_test.keep" || fail "no wl_shm_test.elf"
restore() { cp "$OUT/wl_shm_test.keep" src/userprogs/wl_shm_test.elf; rm -f src/userprogs/kld_apitest.elf build/boot/iso_grub.cfg; }
trap restore EXIT
make -C kld driver=i2chidsim LINUX="$LINUX" -j"$(nproc)" > "$OUT/kld.log" 2>&1 || fail "container build ($OUT/kld.log)"
musl-gcc -static -O2 -o src/userprogs/wl_shm_test.elf src/userprogs/wl_shm_test.c && strip src/userprogs/wl_shm_test.elf || fail "gest client"
cp kld/build/i2chidsim/kld-i2chidsim.elf src/userprogs/kld_apitest.elf
rm -f build/boot/iso_grub.cfg
KURONO_KERNEL_BASE=0x14000000 nice make -C src iso -j10 KURONO_KLD_EMBED=1 \
  KURONO_MENU_LOG="kurono.kld.iommu=0 kurono.kld=apitest kurono.kld.family=i2chidsim kurono.sched=2 kurono.autologin=1 kurono.tp.tracks=1 kurono.tp.log=1 kurono.gui.run=wltest+gest ${TPX:-}" \
  > "$OUT/iso.log" 2>&1 || fail "iso build ($OUT/iso.log)"
cp build/kurono.iso "$OUT/sim.iso"
python3 "$ROOT/tools/touchpad/drive.py" "$OUT/sim.iso" "$OUT" 130 || fail "qemu"
rm -f "$OUT/sim.iso"
L="$OUT/serial.log"
n=0; bad=0
want() {  # name, pattern
    n=$((n+1))
    if grep -qE "$2" "$L"; then echo "ok   $1"; else echo "BAD  $1"; bad=$((bad+1)); fi
}
want "real drivers bind the pad"          'C3.3 scenarios 6/6 PASS'
want "pad size from the descriptor"       '\[tp\] pad 118 x 72 mm'
want "report line with lag"               '\[tp\] 1s reports=[0-9]+ hz=[0-9]+ .* lag_ms=[0-9]+/[0-9]+'
want "tap clicks"                         'tap button 1'
want "palm at the edge ignored"           'contact ignored, edge'
want "palm flag ignored"                  'contact ignored, palm flag'
want "tap while typing refused"           '\[tap\] ignored, typing|contact ignored, typing'
want "client: finger scroll source"       '\[wlg\] axis source finger'
want "client: axis_stop vertical"         '\[wlg\] axis_stop 0 events=[1-9]'
want "client: axis_stop horizontal"       '\[wlg\] axis_stop 1 events=[1-9]'
want "client: pinch"                      '\[wlg\] pinch end updates=[1-9][0-9]* scale100=(1[5-9][0-9]|2[0-9][0-9])'
want "client: hold"                       '\[wlg\] hold begin 2'
want "two finger click is right"          '\[wlg\] button 273 down|press button 2'
want "swipe switches workspace"           'swipe workspaces end at 1'
want "swipe comes back"                   'swipe workspaces end at 0'
want "swipe up opens the overview"        'swipe overview end open= 1'
want "swipe down closes it"               'swipe overview end open= 0'
want "kurono's own windows run on"        'kinetic ended, notches -?[1-9]'
grep -q PANIC "$L" && { echo "BAD  kernel panic"; bad=$((bad+1)); }
if [ "$bad" = 0 ]; then echo "TPE2E PASS $n/$n"; else echo "TPE2E FAIL $bad of $n (log $L)"; exit 1; fi
