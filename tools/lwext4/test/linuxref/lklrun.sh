#!/bin/bash
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
WT=$(cd "$HERE/../../../.." && pwd)
NAME=$(basename "$WT")
TAG=${1:?TAG LEG [SECS]}
LEG=${2:-both}
SECS=${3:-420}
R=$HOME/kw/runs
SERVE=$R/lkl-serve
DISK=$R/${NAME}_$TAG.nvme
RUNIMG=$R/$TAG.img
LOG=$R/$TAG.log
PORT=${PORT:-8099}

case $LEG in both|own|klkl|linux) ;; *) echo "lklrun: leg? (both|own|klkl|linux)"; exit 1 ;; esac

mkdir -p "$SERVE" || exit 1
musl-gcc -O2 -static -o "$SERVE/nsdate" "$HERE/nsdate.c" || exit 1
musl-gcc -O2 -static -o "$SERVE/e4lrw" "$HERE/e4lrw.c" || exit 1
cp "$HERE/lklbench.sh" "$SERVE/lklbench.sh"

if [ "$LEG" = linux ]; then
    # the identical volume file, mounted by a real Linux kernel (e4.lkl=1 runs
    # /lklbench.sh from the initramfs with LEG=linux)
    VOL=${VOL:-$R/lklvol.ext4}
    [ -f "$VOL" ] || { echo "lklrun: $VOL missing (run a klkl/own leg first)"; exit 1; }
    IMG=$VOL LKL=1 bash "$HERE/lrun.sh" "$TAG-lkl" alpine sata "" 0 "$SECS" > /dev/null 2>&1
    grep -aE '^\[lkltest\]|^E4L: mount' "$R/linuxref-$TAG-lkl.log" 2>/dev/null | cut -c1-190
    exit 0
fi

cp $HOME/kw/lkl/out/klkl "$SERVE/klkl" || { echo "lklrun: no klkl (build LKL first)"; exit 1; }
bash "$HERE/mklklvol.sh" "$NAME" "$DISK" > "$R/${NAME}_$TAG.mklkl.log" 2>&1 \
    || { echo "lklrun: mklklvol failed"; tail -5 "$R/${NAME}_$TAG.mklkl.log"; exit 1; }

( cd "$SERVE" && setsid nohup python3 -m http.server "$PORT" --bind 0.0.0.0 > "$SERVE/srv.log" 2>&1 & echo $! > "$SERVE/srv.pid" )
sleep 1

FLAGS="kurono.gui.script=http://10.0.2.2:$PORT/lklbench.sh kurono.ken.enforce=0"
# a clean power-off at 150 s: KLS::Stop() unmounts ext4, so the image the host
# e2fsck sees was unmounted, not killed mid-mount. STOP_RX is the backstop.
export STOP_RX='lkltest\] end'
[ "${NOSTOP:-0}" = 1 ] && export STOP_RX=   # let the real power-off path run (B test)
export STOP_GRACE=6
FLAGS="$FLAGS kurono.power.test=shutdown kurono.power.test.delay=${OFFDELAY:-90000}"
# kurono.ken.enforce=0: klkl needs to open /dev/klkl (an admin-gated raw-partition
# serve) and the gate's answer is a GUI modal nobody can click in a headless run.
# This is a QEMU image boot, never a real disk.
[ "$LEG" = both ] || [ "$LEG" = own ] && FLAGS="$FLAGS kurono.ext4test=1 kurono.ext4replay=1"
# E4FLAGS="...": extra kernel flags for this run (e.g. kurono.ext4.journal=1)
FLAGS="$FLAGS ${E4FLAGS:-}"
DISK=$DISK KERNEL=$WT/build/kurono_base.elf KEEP=1 \
    bash $HOME/kw/smoke.sh "$TAG" "$SECS" "$FLAGS" >/dev/null 2>&1
kill "$(cat "$SERVE/srv.pid" 2>/dev/null)" 2>/dev/null; rm -f "$SERVE/srv.pid"

echo "== serial:"
grep -aE '^\[lkltest\]|\[klkl\]|^\[ext4t\]|EXT4REPLAY|EXT4TEST:|Kernel panic' "$LOG" | cut -c1-190
echo "panics: $(grep -acE 'RAWEXC|KERNEL PANIC' "$LOG")"

echo "== e2fsck:"
while read -r LBL START SECT SSZ; do
    F=$R/${NAME}_$TAG.$LBL.img
    dd if="$RUNIMG" of="$F" bs=512 skip="$START" count="$SECT" status=none 2>/dev/null
    e2fsck -fn "$F" > "$F.fsck" 2>&1; echo "$LBL e2fsck -fn rc=$?"
    grep -vE "^Pass|^e2fsck [0-9]" "$F.fsck" | head -10
    rm -f "$F" "$F.fsck"
done < "$DISK.part"

[ -n "${KEEP:-}" ] || { rm -f "$DISK" "$RUNIMG"; }
