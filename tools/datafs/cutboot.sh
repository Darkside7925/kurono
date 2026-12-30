#!/bin/bash
# cutboot.sh WT DISK.img RAW.img [TAG] - boot one cut state (cutlog.sh with SAVE=K KEEP=1 leaves them
# in <run>.work/c.raw.*.img) in kurono: it must mount read-write by its own replay, hold every
# promised file, take new work and shut down with e2fsck -fn clean. That boot is recorded too, and
# CUTS2 (default 30) second power cuts are made in it, most of them inside the replay and the mount.
# DISK.img is the whole disk of the cutlog run; both are copied, never written. env KEEP=1.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
WT=${1:?usage: cutboot.sh WT DISK RAW [TAG]}; DISK=$2; RAW=$3; TAG=${4:-cutboot}; PR=${RAW%.img}.promise
W=$(wt_dir "$WT"); P=$R/${WT}_${TAG}; N2=${CUTS2:-30}
cp --sparse=always "$DISK" "$P.img" || die "copy"
for x in bus parts layout; do [ -f "$DISK.$x" ] && cp "$DISK.$x" "$P.img.$x"; done
read -r A B <<< "$(part_extent "$P.img" KURONO-DATA)"
dd if="$RAW" of="$P.img" bs=1M seek=$((A * 512)) oflag=seek_bytes conv=notrunc,sparse status=none || die "splice"
# conv=sparse skips zero blocks: put those back too
cmp -s "$RAW" <(dd if="$P.img" bs=1M iflag=skip_bytes,count_bytes skip=$((A * 512)) count=$(stat -c %s "$RAW") status=none) \
  || dd if="$RAW" of="$P.img" bs=1M seek=$((A * 512)) oflag=seek_bytes conv=notrunc status=none
rm -rf "$P.serve"; mkdir -p "$P.serve" "$P.work"; rm -f "$P.work"/*
python3 - "$PR" > "$P.serve/cut.list" <<'PY'
import json, sys
ps, good, fgood = json.load(open(sys.argv[1]))
for k in range(max(1, ps - 4), ps + 1):
    if k in good: print(f"s/{k}/a {k} a 700\ns/{k}/b2 {k} b 9000\ns/{k}/c {k} c 70000")
for k in fgood[-40:]: print(f"f/{k} {k} f 5000")
PY
rm -f "$P.wlog"; truncate -s 16G "$P.wlog"
read -r SRVPID PORT <<< "$(serve_start "$P.serve" "$R/.srv.$$.port")"
trap 'kill $SRVPID 2>/dev/null' EXIT
sed "s/@PORT@/$PORT/; s/@LIST@/cut.list/" "$HERE/workloads/cutboot_check.sh" > "$P.serve/check.sh"
BLKLOG="$P.wlog" bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}" "$P.img" "${SECS:-90}" \
  "kurono.ken.enforce=0 kurono.gui.script=http://10.0.2.2:$PORT/check.sh kurono.power.test=shutdown kurono.power.test.delay=${DOWN:-20000}" > "$P.boot" 2>&1
rc=0; L=$P.log
want=$(wc -l < "$P.serve/cut.list")
grep -aq "\[cutboot\] DONE checked=$want bad=0" "$L" || { echo "cutboot: FAIL guest: $(grep -a '\[cutboot\]' "$L" | tail -3 | tr '\n' ' ')"; rc=1; }
grep -aqE "NOT SERVING|mounted read-only|mounting read-only" "$L" && { echo "cutboot: FAIL $(grep -aE 'NOT SERVING|read-only' "$L" | head -2)"; rc=1; }
grep -aq "unmounted KURONO-DATA" "$L" || { echo "cutboot: FAIL no clean shutdown"; rc=1; }
grep -aqE "KERNEL PANIC|\*\*\* PANIC" "$L" && { echo "cutboot: FAIL panic"; rc=1; }
extract_part "$P.img" KURONO-DATA "$P.after"
e2fsck -fn "$P.after" > "$P.fsck" 2>&1 || { echo "cutboot: FAIL e2fsck -fn after the boot: $(grep -v '^Pass\|^e2fsck' "$P.fsck" | head -3)"; rc=1; }
python3 "$HERE/cutlog.py" --check "$P.after" "$PR" > "$P.chk" 2>&1 || { cat "$P.chk"; rc=1; }
REP=$(grep -ac 'journal replayed' "$L")
PROMISE=$PR python3 "$HERE/cutlog.py" "$RAW" "$P.wlog" "$A" "$B" "$N2" 0 "${SEED:-1}" "$P.work" > "$P.cut2" 2>&1 || { tail -6 "$P.cut2"; rc=1; }
echo "cutboot: $([ $rc = 0 ] && echo PASS || echo FAIL) $(basename "$RAW") promised files=$want kernel replay=$REP second cuts: $(grep 'cuts,' "$P.cut2")"
[ -n "${KEEP:-}" ] || { [ $rc = 0 ] && rm -rf "$P.img" "$P.img".* "$P.wlog" "$P.serve" "$P.after" "$P.work"; }
exit $rc
