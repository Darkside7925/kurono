#!/bin/bash
# qemu_admin.sh [OUTDIR] - desktop session admin prompt for gpt repair
set -u
MYHERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$MYHERE/../.." && pwd)
. "$ROOT/tools/datafs/lib.sh"
OUTDIR=${1:-${SHOTS:-/tmp/kurono/gptfix/shots}}
W=${W:-$ROOT}
R=$HOME/kw/runs
TAG=gp_admin
BASE=$R/$TAG.base.img
DISK=$R/$TAG.img
LOG=$R/$TAG.log
MON=$R/$TAG.mon
QMP=$R/$TAG.qmp
mkdir -p "$OUTDIR"
FAILS=0
check() { if [ "$2" -eq 0 ]; then echo "qemu_admin: PASS $1"; else echo "qemu_admin: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
wait_log() { local i n=$(( $2 * 2 )); for i in $(seq 1 "$n"); do grep -aqE "$1" "$LOG" 2>/dev/null && return 0; sleep 0.5; done; return 1; }
need qemu-system-x86_64 python3
rm -f "$BASE" "$DISK" "$LOG" "$MON" "$QMP"
W=$W bash "$MYHERE/mkinstalled.sh" "$BASE" "$TAG.mk" >/dev/null || { echo "qemu_admin: install base failed"; exit 1; }
cp --sparse=always "$BASE" "$DISK"
python3 - "$DISK" <<'PYD'
import os, sys
p=sys.argv[1]; n=os.path.getsize(p)
with open(p,'r+b') as f: f.seek(n-512); f.write(b'\0'*512)   # backup copy damaged
PYD
T0=$(python3 "$MYHERE/tabhash.py" "$DISK")
QX="-qmp unix:$QMP,server,nowait" MEM=2G SMP=4 \
    setsid bash "$ROOT/tools/datafs/boot.sh" "$W" "$TAG" "$DISK" 120 "kurono.gptadmintest=1" > "$R/$TAG.boot" 2>&1 < /dev/null &
BOOTPID=$!
wait_log '\[admin\] prompt: repair the partition table' 120 || { echo "qemu_admin: no admin prompt"; kill "$BOOTPID" 2>/dev/null; exit 1; }
wait_log 'KSA: prompt up' 20 || echo "qemu_admin: note: KSA prompt up line not seen"
sleep 1
python3 "$MYHERE/drive.py" snap "$MON" "$OUTDIR/admin_prompt.png"
python3 "$MYHERE/drive.py" key "$QMP" esc
wait_log '\[gptadmintest\] DENIED' 30 || { echo "qemu_admin: denial not recorded"; }
grep -aq '\[admin\] denied: repair the partition table' "$LOG"; check "desktop admin prompt refused repair" $?
grep -aq '\[gptrepair\] repaired' "$LOG" && { echo "qemu_admin: FAIL repair ran on deny"; FAILS=$((FAILS+1)); }
sleep 1
python3 "$MYHERE/drive.py" quit "$QMP" >/dev/null 2>&1 || true
wait "$BOOTPID" 2>/dev/null
T1=$(python3 "$MYHERE/tabhash.py" "$DISK")
[ "$T0" = "$T1" ]; check "denied repair left the table bytes unchanged" $?
[ "$(panic_count "$LOG")" = 0 ]; check "no panic" $?
if [ "$FAILS" -eq 0 ]; then echo "qemu_admin: PASS"; exit 0; else echo "qemu_admin: FAIL $FAILS"; exit 1; fi
