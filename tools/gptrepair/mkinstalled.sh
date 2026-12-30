#!/bin/bash
set -u
MYHERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$MYHERE/../.." && pwd)
. "$ROOT/tools/datafs/lib.sh"
OUT=${1:?usage: mkinstalled.sh OUT [TAG]}
TAG=${2:-gp_mkinst_$$}
W=${W:-$ROOT}
R=$HOME/kw/runs
STICK=$R/$TAG.stick.img
LOG=$R/$TAG.log
rm -f "$OUT" "$STICK" "$LOG" "$R/$TAG.mon"
bash "$MYHERE/mkowner.sh" "$OUT" >/dev/null || { echo "mkinstalled: mkowner failed"; exit 1; }
FLAGS="kurono.boot.nodecide=1 kurono.apthreads=1 kurono.installer=1 kurono.installer.auto=1 kurono.setup.linux=none kurono.setup.download=0 kurono.setup.firstboot=0 kurono.res=1280x800"
W=$W bash "$MYHERE/mkstick.sh" "$STICK" "$FLAGS" >/dev/null || { echo "mkinstalled: mkstick failed"; exit 1; }
STOP_RX='\[setup\] page done' STOP_GRACE=2 EFI=1 STICK="$STICK" MEM=2G SMP=4 \
    bash "$ROOT/tools/datafs/boot.sh" "$W" "$TAG" "$OUT" 120 "" > "$R/$TAG.boot" 2>&1
grep -aq '\[installer\] job done' "$LOG" && grep -aq '\[setup\] page done' "$LOG" || {
    echo "mkinstalled: install did not finish"; tail -5 "$R/$TAG.boot"; exit 1; }
rm -f "$STICK"
echo "mkinstalled: PASS $OUT"
