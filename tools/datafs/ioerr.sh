#!/bin/bash
# ioerr.sh WT CASE [TAG] - the disk starts to fail while kurono works on KURONO-DATA (blkdebug).
#   writes  every write fails from then on      flush   every flush fails
#   reads   every read fails for a while        some    one write in the journal fails, once
#   all     everything fails                    blip    writes fail for 6 seconds, then work again
#   stall   nothing fails, but the disk answers nothing for STALL=15 seconds: the volume must go on
#           (over 30: the driver gives up; what was promised must still be there)
# A file whose fsync returned 0 must be there after e2fsck, everything older too, the kernel must not
# panic and must still power off, and the next boot (the disk is fine again) must mount and write.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
WT=${1:?usage: ioerr.sh WT CASE [TAG]}; CASE=${2:?case}; TAG=${3:-ioerr_$CASE}; W=$(wt_dir "$WT"); P=$R/${WT}_${TAG}; FAILS=0
check() { if [ "$2" -eq 0 ]; then echo "ioerr $CASE: PASS $1"; else echo "ioerr $CASE: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
rm -rf "$P".*; mkdir -p "$P.serve"
PACK="$W/build/pack" DEVKIT=0 DATA_MB=400 KFS=0 bash "$HERE/mkdisk.sh" "$P.img" nvme datafs > "$P.mk" 2>&1 || die "mkdisk, see $P.mk"
read -r A B <<< "$(part_extent "$P.img" KURONO-DATA)"
extract_part "$P.img" KURONO-DATA "$P.vol"; J=$(debugfs -R 'blocks <8>' "$P.vol" 2>/dev/null | awk '{ print $5 }'); JS=$((A + J * 8))
case $CASE in
writes) RULE='[{"iotype":"write","errno":5}]'; FOR=0 ;;
blip) RULE='[{"iotype":"write","errno":5}]'; FOR=6 ;;
flush) RULE='[{"iotype":"flush","errno":5}]'; FOR=0 ;;
reads) RULE='[{"iotype":"read","errno":5}]'; FOR=8 ;;
all) RULE='[{"iotype":"read","errno":5},{"iotype":"write","errno":5},{"iotype":"flush","errno":5}]'; FOR=0 ;;
some) RULE="[{\"iotype\":\"write\",\"errno\":5,\"sector\":$JS,\"once\":true}]"; FOR=0 ;;
stall) RULE=""; FOR=0; export STALL_FOR=${STALL:-15} STALL_RX='\[io\] GO' ;;
*) die "case?" ;;
esac
read -r SRVPID PORT <<< "$(serve_start "$P.serve" "$R/.srv.$$.port")"; trap 'kill $SRVPID 2>/dev/null' EXIT
for x in work again; do sed "s/@MODE@/$x/" "$HERE/workloads/ioerr_guest.sh" > "$P.serve/$x.sh"; done
F="kurono.ken.enforce=0 kurono.gui.script=http://10.0.2.2:$PORT"; L=${P}_work.log
IOERR="$RULE" IOERR_RX='\[io\] GO' IOERR_FOR=$FOR DOWN_RX='\[io\] WORKED' DOWN_KEYS='ret ret' bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_work" "$P.img" 200 "$F/work.sh ${EXTRA_FLAGS:-}" > "$P.b0" 2>&1
unset STALL_FOR
grep -aE '^(ioerr|stall)' "$P.b0"; grep -aE '\[io\] (told|fsync|old|sync|WORKED)|\[ext4\].*(READ-ONLY|abort|FAIL|fail)|NOTHING|ext4map\]' "$L" | cut -c1-170 | awk '!s[$0]++' | head -${LINES_MAX:-14}
grep -aq '\[io\] WORKED' "$L"; check "the programs went on" $?
[ "$(panic_count "$L")" = 0 ]; check "no panic" $?
grep -aq 'powering the machine off' "$L"; check "it still powers off (after "Continue?", nothing could be saved)" $?
[ "$CASE" = stall ] && [ "${STALL:-15}" -gt 30 ] && { grep -a '^stall' "$P.b0" > /dev/null && grep -aqE 'TIMEOUT' "$L"; check "a disk that is gone for longer than 30 s is given up on" $?; }
[ "$CASE" = stall ] && [ "${STALL:-15}" -le 30 ] && { grep -a '^stall' "$P.b0" > /dev/null && ! grep -aqE 'TIMEOUT|READ-ONLY|commit failed' "$L"; check "a disk that pauses is waited for" $?; }
case $CASE in writes|all|flush|some) grep -aq 'on screen: the disk failed' "$L"; check "the screen says that nothing can be saved" $? ;; esac
extract_part "$P.img" KURONO-DATA "$P.vol"; e2fsck -fy "$P.vol" > "$P.fsck" 2>&1; echo "  e2fsck -fy rc=$?: $(grep -c . "$P.fsck") lines"; e2fsck -fn "$P.vol" > /dev/null 2>&1; check "e2fsck can repair it" $?
rm -rf "$P.out"; mkdir -p "$P.out"; debugfs -R "rdump /home/user/io $P.out" "$P.vol" > /dev/null 2>&1
python3 - "$P.out/io" "$L" <<'PY'
import os, re, sys
d, log = sys.argv[1], open(sys.argv[2], "rb").read().decode("latin1")
gen = lambda n, c: "".join(f"{n} line {i} {n} {n} {n} {n}\n" for i in range(c)).encode()
bad = []
for k in range(60):
    if k in (1, 2): continue
    p = f"{d}/a{k}"
    if not os.path.exists(p) or open(p, "rb").read() != gen(f"a{k}", 90): bad.append(f"a{k}")
if not (os.path.exists(f"{d}/a2") or os.path.exists(f"{d}/a2.new")): bad.append("a2 (renamed)")
pr = sorted(set(map(int, re.findall(r"\[io\] PROMISE b(\d+)", log))))
for k in pr:
    p = f"{d}/b{k}"
    if not os.path.exists(p) or open(p, "rb").read() != gen(f"b{k}", 400): bad.append(f"b{k}")
print(f"  {len(pr)} files promised after the disk began to fail; lost or wrong: {bad or 'none'}"); sys.exit(bool(bad))
PY
check "nothing that was promised is lost" $?
DOWN_RX='\[io\] AGAIN' bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_again" "$P.img" 150 "$F/again.sh ${EXTRA_FLAGS:-}" > "$P.b1" 2>&1
L=${P}_again.log; grep -aE '\[datafs\]|\[io\]' "$L" | cut -c1-150 | tail -5; grep -aq 'WRITES AGAIN' "$L" && [ "$(panic_count "$L")" = 0 ]; check "the next boot mounts it and writes" $?
extract_part "$P.img" KURONO-DATA "$P.vol"; e2fsck -fn "$P.vol" > "$P.fsck2" 2>&1; r=$?; [ $r = 0 ] || head -20 "$P.fsck2"; check "e2fsck -fn after it rc=$r" $r
[ -n "${KEEP:-}" ] || rm -rf "$P.img" "$P".img.* "$P.vol" "$P.serve" "$P.out"
[ $FAILS = 0 ] && echo "ioerr: PASS all ($WT $TAG)" || echo "ioerr: FAIL $FAILS check(s) ($WT $TAG)"
[ $FAILS = 0 ]
