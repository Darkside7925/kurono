#!/bin/bash
set -u

TAG=${1:?usage: run_scene.sh TAG SCENE LOAD}
SCENE=${2:-all}
LOAD=${3:-none}

RIG=${RIG:-$HOME/kw/scratch/selfhost}
RUN=$RIG/run.sh
KERNEL=${KERNEL:-/mnt/sda4/kw/opt/build/base/kurono_base.elf}
SMP=${SMP:-4}
MEM=${MEM:-4G}
RES=${RES:-2560x1600}
HZ=${HZ:-240}
PER_SECS=${PER_SECS:-5}
REPS=${REPS:-10}
DELAY=${DELAY:-22000}
TRACE=${TRACE:-0}
RAW=${RAW:-1}
LOADFLAGS=${LOADFLAGS:-}
DELAY_EFF=$DELAY
RESULTS=${RESULTS:-/mnt/sda4/kw/opt/results/a1-bench}
NOANALYZE=${NOANALYZE:-0}

HERE=$(cd "$(dirname "$0")" && pwd)
ANALYZE=$HERE/analyze.py

ANIM_SECS=$(( REPS * 16 / 10 + 2 ))
case "$SCENE" in
    drag|resize|idle) NSCENE=1; TOTAL_RUN=$PER_SECS ;;
    scroll-term|scroll-files) NSCENE=1; TOTAL_RUN=$PER_SECS ;;
    wl-drag|wl-resize|many-windows|term-flood|alt-tab|maximize|menu-hover|client-video|full-redraw|tab-hold)
                      NSCENE=1; TOTAL_RUN=$PER_SECS ;;
    anim)             NSCENE=1; TOTAL_RUN=$ANIM_SECS ;;
    scroll)           NSCENE=2; TOTAL_RUN=$(( 2 * PER_SECS )) ;;
    wl)               NSCENE=2; TOTAL_RUN=$(( 2 * PER_SECS )) ;;
    all)              NSCENE=16; TOTAL_RUN=$(( 15 * PER_SECS + ANIM_SECS )) ;;
    *) echo "run_scene: unknown scene '$SCENE' (drag|resize|anim|scroll|scroll-term|scroll-files|idle|wl|wl-drag|wl-resize|many-windows|term-flood|alt-tab|maximize|menu-hover|client-video|full-redraw|tab-hold|all)" >&2; exit 2 ;;
esac
case "$LOAD" in
    none|churn|compiler|firefox|all) ;;
    *) echo "run_scene: unknown load '$LOAD' (none|churn|compiler|firefox|all)" >&2; exit 2 ;;
esac
[ -x "$RUN" ]    || { echo "run_scene: no $RUN" >&2; exit 2; }
[ -f "$KERNEL" ] || { echo "run_scene: no kernel $KERNEL" >&2; exit 2; }

FLAGS="kurono.fluid=$SCENE kurono.fluid.secs=$PER_SECS kurono.fluid.reps=$REPS"
FLAGS="$FLAGS kurono.fluid.delay=$DELAY kurono.gfxstats=1"
[ "$RAW" = "0" ] && FLAGS="$FLAGS kurono.fluid.raw=0"
if [ "$RES" != "none" ] && [ -n "$RES" ] && [ "$RES" != "0" ]; then
    FLAGS="$FLAGS kurono.res=$RES"
fi
if [ "$HZ" != "0" ] && [ -n "$HZ" ]; then
    FLAGS="$FLAGS kurono.panelhz=$HZ kurono.hz=$HZ"
fi
if [ "$TRACE" != "0" ] && [ -n "$TRACE" ]; then
    FLAGS="$FLAGS kurono.gfxtrace=$TRACE"
fi

# background load. churn is a kernel workload runner; compiler/firefox go
# through the terminal autorun, which needs a longer warm-up before scene 1.
case "$LOAD" in
    none) ;;
    churn)    FLAGS="$FLAGS kurono.churn=1 kurono.churn.rounds=0"
              [ "$DELAY_EFF" -lt 26000 ] && DELAY_EFF=26000 ;;
    compiler)
        FLAGS="$FLAGS kurono.gui.run=busybox+sh+/system/bin/kurono-selftest"
        [ "$DELAY_EFF" -lt 25000 ] && DELAY_EFF=25000 ;;
    firefox)
        FLAGS="$FLAGS kurono.gui.run=@firefox"
        [ "$DELAY_EFF" -lt 35000 ] && DELAY_EFF=35000 ;;
    all)
        FLAGS="$FLAGS kurono.churn=1 kurono.churn.rounds=0"
        FLAGS="$FLAGS kurono.gui.run=busybox+sh+/system/bin/kurono-selftest"
        [ "$DELAY_EFF" -lt 25000 ] && DELAY_EFF=25000 ;;
esac
# the delay flag was written before the load was known: rewrite it.
if [ "$DELAY_EFF" != "$DELAY" ]; then
    FLAGS=$(echo "$FLAGS" | sed "s/kurono\.fluid\.delay=[0-9]*/kurono.fluid.delay=$DELAY_EFF/")
fi
[ -n "$LOADFLAGS" ] && FLAGS="$FLAGS $LOADFLAGS"

if [ -z "${SECS:-}" ]; then
    DELAY_NOW=$DELAY_EFF
    SECS=$(( 12 + DELAY_NOW / 1000 + NSCENE * 4 + TOTAL_RUN + 8 ))
    [ "$SECS" -lt 45 ] && SECS=45
fi

mkdir -p "$RESULTS/logs" "$RESULTS/reports"

# one QEMU at a time: serialise on a lock. Other runners do not use it, so this only orders runs
# from this script.
LOCK=${TMPDIR:-/tmp}/a1-bench-qemu.lock
exec 9>"$LOCK"
if ! flock -w 1200 9; then
    echo "run_scene: another fluid benchmark boot holds $LOCK" >&2
    exit 2
fi

BASE_IMG=${BASE:-$RIG/base_dk.img}
P1SRC=$(sgdisk -i 1 "$BASE_IMG" 2>/dev/null | awk '/First sector/{print $3}')
SHA0=""
[ -n "$P1SRC" ] && SHA0=$(dd if="$BASE_IMG" bs=1M skip=$((P1SRC/2048)) count=64 status=none | sha256sum | cut -c1-16)

echo "run_scene: tag=$TAG scene=$SCENE load=$LOAD secs=$SECS"
echo "  kernel: $KERNEL"
echo "  flags : $FLAGS"

START=$(date +%s)
( cd "$RIG" && \
  BASE="$BASE_IMG" KERNEL="$KERNEL" SMP="$SMP" MEM="$MEM" \
  EXTRA="${EXTRA:-}" QX="${QX:-}" KEEP="${KEEP:-}" \
  ./run.sh "$TAG" "$SECS" "$FLAGS" ) 2>&1 | sed 's/^/  /'
RC=${PIPESTATUS[0]}
END=$(date +%s)

LOG=$RIG/$TAG.log
OUTLOG=$RESULTS/logs/$TAG.log
if [ ! -f "$LOG" ]; then
    echo "run_scene: run.sh produced no serial log ($LOG)" >&2
    exit 2
fi
cp -f "$LOG" "$OUTLOG"
{
    echo "tag=$TAG"
    echo "scene=$SCENE"
    echo "load=$LOAD"
    echo "kernel=$KERNEL"
    echo "flags=$FLAGS"
    echo "secs=$SECS"
    echo "wall_s=$((END-START))"
    echo "host=$(uname -n) date=$(date -Is)"
} > "$RESULTS/logs/$TAG.meta"

SHA1=""
[ -n "$P1SRC" ] && SHA1=$(dd if="$BASE_IMG" bs=1M skip=$((P1SRC/2048)) count=64 status=none | sha256sum | cut -c1-16)
if [ -n "$SHA0" ] && [ "$SHA0" != "$SHA1" ]; then
    echo "run_scene: WARNING: the source image's partition 1 changed during the run" | tee -a "$RESULTS/logs/$TAG.meta"
fi

if [ "$NOANALYZE" = "1" ]; then
    echo "run_scene: log $OUTLOG (no report)"
    exit 0
fi
AHZ=${ANALYZE_HZ:-$HZ}
[ "$AHZ" = "0" ] && AHZ=240
python3 "$ANALYZE" "$OUTLOG" --hz "$AHZ" \
    --json "$RESULTS/reports/$TAG.json" --report "$RESULTS/reports/$TAG.txt"
echo "run_scene: log $OUTLOG"
echo "run_scene: report $RESULTS/reports/$TAG.txt  json $RESULTS/reports/$TAG.json"
exit 0

# end
