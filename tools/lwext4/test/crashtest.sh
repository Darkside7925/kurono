#!/bin/bash
set -u
N=${1:-4}
SECS=${2:-45}
EXTRA=${EXTRA:-}
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
KERNEL=${KERNEL:-$ROOT/build/kurono_base.elf}
RUNS=$HOME/kw/runs
T=${TMPDIR:-/tmp}/ext4crash.$$
mkdir -p "$T" || exit 1
trap 'rm -rf "$T"' EXIT
[ -f "$KERNEL" ] || { echo "crashtest: KERNEL $KERNEL not found" >&2; exit 1; }
case "$N$SECS" in *[!0-9]*) echo "crashtest: N and SECS must be integers" >&2; exit 1 ;; esac

clean=0; marked=0; fsck_ok=0; torn=0; hard=0
for i in $(seq 1 "$N"); do
    IMG=$T/c$i.img
    "$HERE/ext4img.sh" "$IMG" 256M >/dev/null || { echo "crashtest: ext4img $i failed" >&2; break; }
    KERNEL="$KERNEL" IMG="$IMG" KEEP=1 "$HERE/qemu_ext4.sh" "$KERNEL" crash$i "$SECS" \
        "kurono.ext4test=1 ${EXTRA}" >/dev/null 2>&1
    RUN=$RUNS/ext4_crash$i.ext4.img
    if [ ! -f "$RUN" ]; then echo "crashtest: run $i produced no image" >&2; continue; fi

    ST=$(dumpe2fs -h "$RUN" 2>/dev/null | sed -n 's/^Filesystem state: *//p')
    case "$ST" in
        clean) echo "run $i: FAIL still says clean after a mid-run kill (in-use marker regressed)" ;;
        "")    echo "run $i: ? no state line" ;;
        *)     marked=$((marked + 1));
               echo "run $i: state='$ST' (correct)" ;;
    esac
    JS=$(dumpe2fs -h "$RUN" 2>/dev/null | sed -n 's/^Journal start: *//p')
    echo "  journal start=${JS:-?}  (nonzero = committed, replay needed)"
    if [ -n "${JS:-}" ] && [ "$JS" != "0" ]; then
        debugfs -R "logdump -a" "$RUN" 2>&1 | sed -n '2,7p' | sed 's/^/    /'
    fi

    FS=$T/c$i.fsck
    e2fsck -fn "$RUN" >"$FS" 2>&1; RC=$?
    if grep -qiE "cross-link|multiply-claimed|checksum does not match|Unreachable|bad magic|Directory inode.*invalid" "$FS"; then
        hard=$((hard + 1)); echo "  FAIL hard inconsistency:"; grep -iE "cross-link|multiply|checksum|Unreachable|bad magic" "$FS" | head -4 | sed 's/^/    /'
    elif [ "$RC" -eq 0 ]; then
        fsck_ok=$((fsck_ok + 1)); echo "  e2fsck: clean"
    else
        torn=$((torn + 1))
        echo "  e2fsck=$RC (torn write-back state, not corruption):"
        grep -vE "^(Pass|e2fsck|$)" "$FS" | grep -vE "narrower|Optimize\? no|^$" | head -4 | sed 's/^/    /'
    fi
    if [ "${KEEP:-0}" = 1 ]; then
        echo "  kept $RUN (log $RUNS/ext4_crash$i.log)"
        rm -f "$RUNS/ext4_crash$i.boot.img" "$RUNS/ext4_crash$i.iso"
    else
        rm -f "$RUN" "$RUNS/ext4_crash$i.boot.img" "$IMG" "$RUNS/ext4_crash$i.iso" "$RUNS/ext4_crash$i.log"
    fi
done

echo "crashtest: $marked/$N marked in use, $fsck_ok/$N e2fsck clean, $torn/$N torn-but-usable, $hard/$N hard failures"
[ "$hard" -eq 0 ] && [ "$marked" -eq "$N" ] && { echo "CRASHTEST: PASS"; exit 0; }
echo "CRASHTEST: FAIL"; exit 1
