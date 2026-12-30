#!/bin/bash
# ui_scroll.sh N RES MODE [OUTDIR]
#   MODE = setup | recovery. builds a disk with N partitions, damages the primary
#   copy, opens the repair page and captures top and scrolled screenshots
set -u
MYHERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$MYHERE/../.." && pwd)
. "$ROOT/tools/datafs/lib.sh"
N=${1:?usage: ui_scroll.sh N RES MODE [OUTDIR]}
RES=${2:-1280x800}
MODE=${3:-setup}
OUTDIR=${4:-${SHOTS:-/tmp/kurono/gptfix/shots}}
W=${W:-$ROOT}
R=$HOME/kw/runs
TAG="gp_ui_${MODE}_${N}_${RES//x/_}"
BASE=$R/$TAG.base.img
DISK=$R/$TAG.img
STICK=$R/$TAG.stick.img
LOG=$R/$TAG.log
MON=$R/$TAG.mon
QMP=$R/$TAG.qmp
mkdir -p "$OUTDIR"
FAILS=0
check() { if [ "$2" -eq 0 ]; then echo "ui_scroll: PASS $1"; else echo "ui_scroll: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
wait_log() { local i n=$(( $2 * 2 )); for i in $(seq 1 "$n"); do grep -aqE "$1" "$LOG" 2>/dev/null && return 0; sleep 0.5; done; return 1; }
drive() { python3 "$MYHERE/drive.py" "$@"; }
snap() { drive snap "$MON" "$OUTDIR/$1"; }
sq() { drive quit "$QMP" >/dev/null 2>&1 || true; }
need sgdisk truncate python3 qemu-system-x86_64
rm -f "$BASE" "$DISK" "$STICK" "$LOG" "$MON" "$QMP"
truncate -s 6G "$BASE"
args=(-a 1)
for i in $(seq 1 "$N"); do
    s=$(( 2048 + (i - 1) * 133120 ))
    e=$(( s + 131071 ))
    ty=0700; [ "$i" = 1 ] && ty=ef00
    args+=(-n "$i:$s:$e" -t "$i:$ty" -c "$i:Partition $i")
done
sgdisk "${args[@]}" "$BASE" >/dev/null || { echo "ui_scroll: sgdisk failed"; exit 1; }
cp --sparse=always "$BASE" "$DISK"
python3 - "$DISK" <<'PYD'
import sys
p=sys.argv[1]
with open(p,'r+b') as f: f.seek(512); f.write(b'\0'*512)
PYD
if [ "$MODE" = setup ]; then
    FLAGS="kurono.boot.nodecide=1 kurono.apthreads=1 kurono.installer=1 kurono.setup.linux=none kurono.setup.download=0 kurono.setup.firstboot=0 kurono.res=$RES"
    W=$W bash "$MYHERE/mkstick.sh" "$STICK" "$FLAGS" >/dev/null || { echo "ui_scroll: mkstick failed"; exit 1; }
    QX="-qmp unix:$QMP,server,nowait" EFI=1 STICK="$STICK" MEM=2G SMP=4 \
        setsid bash "$ROOT/tools/datafs/boot.sh" "$W" "$TAG" "$DISK" 180 "" > "$R/$TAG.boot" 2>&1 < /dev/null &
    BOOTPID=$!
    wait_log '\[setup\] page welcome' 300 || { echo "ui_scroll: setup did not reach welcome"; kill "$BOOTPID" 2>/dev/null; exit 1; }
    sleep 2
    if [ "$RES" = 1280x800 ]; then W1=1280; H1=800; X_REPAIR="182 503"; else W1=2560; H1=1600; X_REPAIR="355 987"; fi
    for i in $(seq 1 12); do grep -aq '\[setup\] page disks' "$LOG" && break; drive key "$QMP" ret >/dev/null 2>&1 || true; sleep 1; done
    wait_log '\[gptrepair\] inspect nvme0n1: primary damaged' 20 || echo "ui_scroll: note: damaged inspect not seen"
    sleep 1
    drive click "$QMP" "$W1" "$H1" $X_REPAIR
    wait_log '\[setup\] page gptrepair' 20 || { echo "ui_scroll: repair page not opened"; sq; exit 1; }
    sleep 2
    snap "scroll_setup_${N}_${RES}_top.png"
    drive keyrep "$QMP" "$((N + 4))" down
    sleep 1
    snap "scroll_setup_${N}_${RES}_bottom.png"
    grep -aq '\[setup\] page gptrepair' "$LOG"; check "setup repair page still open" $?
    [ "$(panic_count "$LOG")" = 0 ]; check "no panic" $?
    sq
    wait "$BOOTPID" 2>/dev/null
else
    [ -r "$W/build/boot/kurono_efi_file.efi" ] || { echo "ui_scroll: missing kurono_efi_file.efi"; exit 1; }
    FLAGS="kurono.boot.nodecide=1 kurono.apthreads=1 kurono.mode=recovery kurono.recovery.page=disks kurono.res=$RES"
    EFI_LOADER="$W/build/boot/kurono_efi_file.efi" W=$W bash "$MYHERE/mkstick.sh" "$STICK" "$FLAGS" >/dev/null || { echo "ui_scroll: mkstick failed"; exit 1; }
    QX="-qmp unix:$QMP,server,nowait -global VGA.xres=${RES%x*} -global VGA.yres=${RES#*x}" EFI=1 STICK="$STICK" MEM=2G SMP=4 \
        setsid bash "$ROOT/tools/datafs/boot.sh" "$W" "$TAG" "$DISK" 180 "" > "$R/$TAG.boot" 2>&1 < /dev/null &
    BOOTPID=$!
    wait_log '\[recovery\] home screen reached' 300 || { echo "ui_scroll: recovery did not reach home"; kill "$BOOTPID" 2>/dev/null; exit 1; }
    sleep 1
    drive key "$QMP" down ret
    wait_log '\[gptrepair\] inspect nvme0n1: primary damaged' 20 || { echo "ui_scroll: recovery inspect failed"; sq; exit 1; }
    sleep 1
    drive key "$QMP" ret
    sleep 1
    snap "scroll_recovery_${N}_${RES}_top.png"
    drive keyrep "$QMP" "$((N * 2 + 8))" down
    sleep 1
    snap "scroll_recovery_${N}_${RES}_bottom.png"
    [ "$(panic_count "$LOG")" = 0 ]; check "no panic" $?
    sq
    wait "$BOOTPID" 2>/dev/null
fi
a=$(md5sum "$OUTDIR/scroll_${MODE}_${N}_${RES}_top.png" | cut -d' ' -f1)
b=$(md5sum "$OUTDIR/scroll_${MODE}_${N}_${RES}_bottom.png" | cut -d' ' -f1)
if [ "$MODE" = setup ] || [ "$N" -gt 20 ]; then
    [ "$a" != "$b" ]; check "scrolled view changed" $?
else
    echo "ui_scroll: all $N partitions visible in one pane"
fi
rm -f "$STICK"
if [ "$FAILS" -eq 0 ]; then echo "ui_scroll: $MODE $N $RES PASS"; exit 0; else echo "ui_scroll: $MODE $N $RES FAIL $FAILS"; exit 1; fi
