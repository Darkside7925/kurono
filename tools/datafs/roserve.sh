#!/bin/bash
# roserve.sh WT [TAG] - KURONO-DATA cannot be mounted for writing (its journal is damaged).
#
# The files must still be there to read, every write must be refused, the screen must say so and offer
# Recovery, and no byte of KURONO-DATA may change, whatever kurono.datafs says. A home that starts empty
# or an old store coming alive would be the worst answer. After e2fsck -fy (what Recovery runs)
# everything goes on. kurono.datafs.fakereal=1 makes a qemu disk count as a real one. The notice and the
# offer are in runs/WT_TAG_look1.png. Env KEEP=1.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
WT=${1:?usage: roserve.sh WT [TAG]}; TAG=${2:-roserve}; W=$(wt_dir "$WT"); P=$R/${WT}_${TAG}; FAILS=0
check() { if [ "$2" -eq 0 ]; then echo "roserve: PASS $1"; else echo "roserve: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
rm -rf "$P".*; mkdir -p "$P.serve"
PACK="$W/build/pack" DEVKIT=0 DATA_MB=400 KFS=0 bash "$HERE/mkdisk.sh" "$P.img" nvme datafs > "$P.mk" 2>&1 || die "mkdisk, see $P.mk"
read -r SRVPID PORT <<< "$(serve_start "$P.serve" "$R/.srv.$$.port")"; trap 'kill $SRVPID 2>/dev/null' EXIT
for x in fill crash look back; do sed "s/@MODE@/$x/" "$HERE/workloads/roserve_guest.sh" > "$P.serve/$x.sh"; done
F="kurono.ken.enforce=0 kurono.gui.script=http://10.0.2.2:$PORT"; REAL="kurono.datafs.fakereal=1"
hash_data() { read -r a b <<< "$(part_extent "$P.img" KURONO-DATA)"; dd if="$P.img" bs=1M iflag=skip_bytes,count_bytes skip=$((a * 512)) count=$(((b - a + 1) * 512)) status=none | sha256sum | cut -c1-32; }
hash_root() { read -r a b <<< "$(part_extent "$P.img" KURONO)"; python3 "$HERE/fathash.py" "$P.img@@$((a * 512))" | grep -vE '^::/(KURONO\.LOG|HWTRIAL\.CFG) ' | sort; }   # the log, and the driver trial marks every boot writes
val() { grep -ao "\[ro\] $2.*" "${P}_$1.log" | head -1 | tr -d '\r'; }
DOWN_RX='\[ro\] FILLED' bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_fill" "$P.img" 150 "$F/fill.sh" > "$P.b0" 2>&1
S0=$(val fill SUM); [ -n "$S0" ]; check "filled, clean power off: $S0" $?
cp --sparse=always "$P.img" "$P.clean"
extract_part "$P.img" KURONO-DATA "$P.vol"; J=$(debugfs -R "blocks <8>" "$P.vol" 2>/dev/null | awk '{ print $1 }'); read -r a b <<< "$(part_extent "$P.img" KURONO-DATA)"
dd if=/dev/urandom of="$P.img" bs=512 seek=$((a + J * 8)) count=8 conv=notrunc status=none; echo "  journal superblock, block $J of the volume, overwritten"
look() {   # NAME WHAT [FLAG] [CRASHCHECK]
    local h rh; h=$(hash_data); rh=$(hash_root)
    BLKDBG="${5:-}" SNAP_AT_RX='serving KURONO-DATA READ-ONLY' SNAP_DELAY=${SNAPD:-14} SNAP_OUT="${P}_$1.png" DOWN_RX='\[ro\] LOOKED' bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_$1" "$P.img" 150 "$F/look.sh $REAL ${3:-}" > "$P.b1" 2>&1
    L=${P}_$1.log; grep -a '\[datafs\]' "$L" | cut -c1-150 | tail -8
    grep -aq 'serving KURONO-DATA READ-ONLY: it could not be mounted for writing' "$L"; check "$2: served read-only" $?
    if [ "${4:-}" = crashfallback ]; then
        grep -aq 'could NOT be replayed in ram; RECOVER cleared in the ram copy' "$L"; check "$2: the failed ram replay was dropped and RECOVER cleared only in ram" $?
        grep -aq 'the last session.s log was replayed in ram' "$L" && check "$2: did not keep a failed replay" 1 || check "$2: did not keep a failed replay" 0
    fi
    grep -aq 'on screen: nothing is saved in this session' "$L" && grep -aq 'on screen: restart into Recovery to repair the data volume' "$L"; check "$2: the screen says so and offers Recovery" $?
    [ "$(grep -ac "\[ro\] SUM" "$L")" -ge 2 ] && [ "$(grep -ao '\[ro\] SUM.*' "$L" | tr -d '\r' | sort -u)" = "$S0" ]; check "$2: every file is there" $?
    [ "$(val "$1" note)" = "[ro] note=second link=file 7 55433 moved=file 199 1575881" ]; r=$?; check "$2: $(val "$1" note)" $r
    [ "$(val "$1" 'refused 9')" = "[ro] refused 9 of 9" ]; r=$?; check "$2: every write refused ($(grep -a '\[ro\] ACCEPTED' "$L" | head -3 | cut -c1-90 | tr '\n' ' '))" $r
    [ "$(val "$1" tmp)" = "[ro] tmp=ok" ]; check "$2: /tmp still works" $?
    grep -aq 'powering the machine off' "$L" && [ "$(panic_count "$L")" = 0 ]; check "$2: clean power off, no panic" $?
    [ "$(hash_data)" = "$h" ]; check "$2: not a byte of KURONO-DATA changed" $?
    diff <(printf '%s\n' "$rh") <(hash_root) > "$P.rootdiff"; r=$?; [ $r -eq 0 ] || cut -c1-100 "$P.rootdiff" | head -6
    check "$2: nothing but KURONO.LOG and HWTRIAL.CFG changed on KURONO" $r; }
look look1 "journal damaged"; look look2 "journal damaged, kurono.datafs=kfs given" kurono.datafs=kfs
extract_part "$P.img" KURONO-DATA "$P.vol"; e2fsck -fy "$P.vol" > "$P.repair" 2>&1; r=$?; [ $r -le 2 ]; check "e2fsck -fy repairs it rc=$r" $?; e2fsck -fy "$P.vol" >> "$P.repair" 2>&1
dd if="$P.vol" of="$P.img" bs=1M seek=$((a * 512)) oflag=seek_bytes conv=notrunc status=none
DOWN_RX='\[ro\] BACK' bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_back" "$P.img" 150 "$F/back.sh $REAL" > "$P.b2" 2>&1
[ "$(val back SUM)" = "$S0" ] && [ "$(val back note)" = "[ro] note=third" ] && grep -aq 'unmounted KURONO-DATA' "${P}_back.log"; check "repaired: every file, and saving works" $?
extract_part "$P.img" KURONO-DATA "$P.vol"; e2fsck -fn "$P.vol" > "$P.fsck" 2>&1; r=$?; [ $r -eq 0 ] || grep -vE '^Pass [0-9]|^e2fsck [0-9]|^$' "$P.fsck" | head -8; check "e2fsck -fn rc=$r" $r
# crash: leave a live committed-uncheckpointed journal log, then kill the VM (no unmount, no clean
# shutdown) and damage the journal either at its superblock or in the middle of its live log
cp --sparse=always "$P.clean" "$P.img"
STOP_RX='\[ro\] CRASHSTATE' STOP_GRACE=0 bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_crash" "$P.img" 120 "$F/crash.sh $REAL kurono.ext4.jbdstop=1" > "$P.bc" 2>&1
LC=${P}_crash.log
grep -aE '\[ext4\].*(jbdstop|journal)|\[ro\]' "$LC" | cut -c1-150 | tail -8
grep -aq '\[ro\] CRASHSTATE' "$LC"; check "crash state: the workload ran and the VM was cut" $?
grep -aq 'jbdstop: transaction committed and left uncheckpointed' "$LC"; check "crash state: a committed transaction is left in the log" $?
cp --sparse=always "$P.img" "$P.crash.img"
extract_part "$P.crash.img" KURONO-DATA "$P.cvol"
python3 - "$P.cvol" <<'PY'
import struct, sys
f = open(sys.argv[1], 'rb'); f.seek(1024); sb = f.read(1024)
inc = struct.unpack_from('<I', sb, 0x60)[0]; st = struct.unpack_from('<H', sb, 0x3a)[0]
sys.exit(0 if (inc & 4) else 1)
PY
check "crash state: RECOVER is set in the ext4 superblock" $?
J0=$(debugfs -R 'blocks <8>' "$P.cvol" 2>/dev/null | awk '{ print $1 }')
read -r ca cb <<< "$(part_extent "$P.crash.img" KURONO-DATA)"
# crash A: the journal superblock destroyed
cp --sparse=always "$P.crash.img" "$P.img"
dd if=/dev/urandom of="$P.img" bs=512 seek=$((ca + J0 * 8)) count=8 conv=notrunc status=none
look crash1 "crash, journal superblock destroyed" "" crashfallback
# crash B: a read error on a block in the middle of the live journal transaction makes the ram
# replay fail; the failed replay is dropped, RECOVER cleared only in the ram superblock
cp --sparse=always "$P.crash.img" "$P.img"
debugfs -R "dump <8> $P.jrn" "$P.cvol" > /dev/null 2>&1
MID=$(python3 - "$P.jrn" <<'PY'
import struct, sys
d = open(sys.argv[1], 'rb').read()
bs, maxlen, first, seq, start = struct.unpack_from('>IIIII', d, 12)
if start == 0: print(-1); sys.exit()
commit = -1
for l in range(start + 1, min(maxlen, start + 4096)):
    if l * bs + 12 > len(d): break
    magic, typ, sq = struct.unpack_from('>III', d, l * bs)
    if magic == 0xC03B3998 and typ == 2 and sq == seq: commit = l; break
if commit < 0: print(-1); sys.exit()
mid = start + max(1, (commit - start) // 2)
if mid >= commit: mid = start + 1
print(mid)
PY
)
[ "${MID:-0}" -gt 0 ]; check "crash live log: found the middle log block ($MID)" $?
PB=$(debugfs -R "bmap <8> $MID" "$P.cvol" 2>/dev/null | awk 'NF==1 { print $1 }')
[ -n "$PB" ]; check "crash live log: mapped log block $MID to physical block ${PB:-?}" $?
RULE="inject-error.0.event=none,inject-error.0.immediately=true,inject-error.0.iotype=read,inject-error.0.errno=5,inject-error.0.sector=$((ca + PB * 8))"
look crash2 "crash, read error on a block in the middle of the live log" "" crashfallback "$RULE"
[ -n "${KEEP:-}" ] || rm -rf "$P.img" "$P.clean" "$P.crash.img" "$P.cvol" "$P.jrn" "$P".img.* "$P.vol" "$P.serve"
[ $FAILS = 0 ] && echo "roserve: PASS all ($WT $TAG)" || echo "roserve: FAIL $FAILS check(s) ($WT $TAG)"
[ $FAILS = 0 ]
