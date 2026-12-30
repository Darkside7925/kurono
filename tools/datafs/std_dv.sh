#!/bin/bash
# std_dv.sh KERNEL TAG - standard tests with a KURONO-DATA ext4 volume mounted.
# Builds a test disk with a KURONO partition, a KURONO-DATA ext4 volume (mkdisk.sh
# datafs) and a small KURONO-LINUX volume for mmaptest. Each test runs as its own
# VM through $HOME/kw/smoke.sh. PASS needs the test verdict and the log
# proof that KURONO-DATA is really mounted. Prints one PASS/FAIL line per test.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"

KERNEL=${1:-}
TAG=${2:-}
[ -n "$KERNEL" ] && [ -n "$TAG" ] || die "usage: std_dv.sh KERNEL TAG"
[ -f "$KERNEL" ] || die "kernel not found: $KERNEL"
WTR=$(cd "$HERE/../.." && pwd)
KDIR=$(cd "$(dirname "$KERNEL")" && pwd)
if [ -z "${PACK:-}" ]; then
    if [ -d "$KDIR/pack" ] && [ -n "$(ls -A "$KDIR/pack" 2>/dev/null)" ]; then PACK="$KDIR/pack"
    elif [ -d "$WTR/build/pack" ] && [ -n "$(ls -A "$WTR/build/pack" 2>/dev/null)" ]; then PACK="$WTR/build/pack"
    else die "pack dir not found (set PACK=)"; fi
fi
SMOKE=$HOME/kw/smoke.sh
[ -f "$SMOKE" ] || die "missing $SMOKE"
MASTER="$R/std_dv_${TAG}_master.img"

if [ "${REUSE_DISK:-0}" != 1 ] || [ ! -f "$MASTER" ]; then
    echo "std_dv: building master disk $MASTER"
    PACK="$PACK" LINUX=1 LINUX_MB=${LINUX_MB:-256} DATA_MB=${DATA_MB:-1024} DEVKIT=${DEVKIT:-1} \
        bash "$HERE/mkdisk.sh" "$MASTER" nvme datafs > "$R/std_dv_${TAG}_mkdisk.log" 2>&1
    if [ $? -ne 0 ] || ! grep -q 'mkdisk: PASS' "$R/std_dv_${TAG}_mkdisk.log"; then
        tail -12 "$R/std_dv_${TAG}_mkdisk.log"
        die "mkdisk failed (see $R/std_dv_${TAG}_mkdisk.log)"
    fi
fi

PASSES=0
FAILS=0
run_test() {  # run_test NAME SECS FLAGS PASS_RE STOP_RE
    local name=$1 secs=$2 flags=$3 pat=$4 stop=$5
    local tag="${TAG}_${name}"
    local log="$R/$tag.log"
    echo "== std_dv $name =="
    DISK="$MASTER" KERNEL="$KERNEL" STOP_RX="$stop" STOP_GRACE=3 \
        bash "$SMOKE" "$tag" "$secs" "$flags" > "$R/$tag.smoke" 2>&1
    local verdict=0
    grep -aqE "$pat" "$log" 2>/dev/null || verdict=1
    local mounted=1
    grep -aq '\[datafs\] mounted KURONO-DATA read-write' "$log" 2>/dev/null || mounted=0
    grep -aq '\[datafs\] mounted /home from the data volume' "$log" 2>/dev/null || mounted=0
    grep -aq '\[datafs\] Active: the mount table serves the volume' "$log" 2>/dev/null || mounted=0
    local panics=0
    panics=$(grep -acE 'RAWEXC|KERNEL PANIC' "$log" 2>/dev/null || true)
    local why=""
    [ $verdict -eq 0 ] || why="$why no-pass-line"
    [ $mounted -eq 1 ] || why="$why volume-not-mounted"
    [ "$panics" -eq 0 ] || why="$why panics=$panics"
    if [ -z "$why" ]; then
        echo "std_dv: PASS $name"
        PASSES=$((PASSES + 1))
    else
        echo "std_dv: FAIL $name ($why ) log=$log"
        FAILS=$((FAILS + 1))
    fi
}

run_test klstest  60  "kurono.klstest=1" \
    '\[KLS\] self-test: ALL PASS' '\[KLS\] self-test: (ALL PASS|FAILURES)'
run_test uatest   120 "kurono.uatest=1" \
    '\[uatest\] OVERALL PASS' '\[uatest\] OVERALL (PASS|FAIL)'
run_test devtest  150 "kurono.devtest=1" \
    'KSELFTEST: PASS' 'KSELFTEST: (PASS|FAIL)'
run_test opentest 120 "kurono.opentest=1" \
    '\[opentest\] DONE pass=[0-9]+ fail=0' '\[opentest\] DONE pass='
run_test shmtest  300 "kurono.shmtest=1" \
    'SHMTEST: PASS' 'SHMTEST: (PASS|FAIL)'
run_test ipctest  120 "kurono.ipctest=1" \
    '\[ipctest\] DONE pass=[0-9]+ fail=0' '\[ipctest\] DONE pass='
run_test proctest 120 "kurono.proctest=1" \
    '\[proctest\] DONE pass=[0-9]+ fail=0' '\[proctest\] DONE pass='
run_test limtest  180 "kurono.limtest=1" \
    '\[limtest\] DONE pass=[0-9]+ fail=0' '\[limtest\] DONE pass='
run_test lotest   120 "kurono.lotest=1" \
    '\[lotest\] DONE pass=[0-9]+ fail=0' '\[lotest\] DONE pass='
run_test mmaptest 180 "kurono.mmaptest=1 kurono.mmaptest.mounted=1" \
    'MMAPTEST: PASS' 'MMAPTEST: (PASS|FAIL)'
run_test dvtest   240 "kurono.dvtest=1" \
    'DVTEST: PASS' 'DVTEST: (PASS|FAIL)'

echo "std_dv: summary pass=$PASSES fail=$FAILS tag=$TAG kernel=$KERNEL"
[ "$FAILS" -eq 0 ]
