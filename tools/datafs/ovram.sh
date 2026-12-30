#!/bin/bash
# ovram.sh WT [TAG] - a crashed volume whose journal is larger than the RAM overlay must still
# mount read-write by replaying on the disk. kurono.datafs.ovmax=N caps the overlay pages (qemu
# only); without it the same cut replays normally. The committed file must be there and
# e2fsck -fn clean afterwards.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
WT=${1:?usage: ovram.sh WT [TAG]}; TAG=${2:-ovram}; W=$(wt_dir "$WT"); P=$R/${WT}_${TAG}; FAILS=0
check() { if [ "$2" -eq 0 ]; then echo "ovram: PASS $1"; else echo "ovram: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
need sgdisk truncate dd debugfs e2fsck
rm -rf "$P".*; mkdir -p "$P.serve"
PACK="$W/build/pack" DEVKIT=0 DATA_MB=200 KFS=0 bash "$HERE/mkdisk.sh" "$P.img" nvme datafs > "$P.mk" 2>&1 || die "mkdisk, see $P.mk"
cat > "$P.serve/fill.sh" <<'EOS'
#!/busybox sh
B=busybox; D=/home/user/ov
$B mkdir -p $D
echo base > $D/base
echo old > $D/committed
i=0; while [ $i -lt 40 ]; do echo "file $i" > $D/f$i; i=$((i+1)); done
$B sync
echo "[ov] FILLED" > /dev/kmsg
EOS
cat > "$P.serve/crash.sh" <<'EOS'
#!/busybox sh
B=busybox; D=/home/user/ov
echo committed > $D/committed
$B sync
echo "[ov] CRASHSTATE" > /dev/kmsg
$B sleep 60
EOS
cat > "$P.serve/check.sh" <<'EOS'
#!/busybox sh
B=busybox; D=/home/user/ov
echo "[ov] committed=$(cat $D/committed)" > /dev/kmsg
$B sync
EOS
read -r SPID PORT <<< "$(serve_start "$P.serve" "$R/.srv.$$.port")"; trap 'kill $SPID 2>/dev/null' EXIT
F="kurono.ken.enforce=0 kurono.gui.script=http://10.0.2.2:$PORT"
DOWN_RX='\[ov\] FILLED' bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_fill" "$P.img" 120 \
  "$F/fill.sh" > "$P.b0" 2>&1
grep -aq '\[ov\] FILLED' "$R/${WT}_${TAG}_fill.log" && [ "$(panic_count "$R/${WT}_${TAG}_fill.log")" = 0 ]; check "fill boot" $?
STOP_RX='\[ov\] CRASHSTATE' STOP_GRACE=0 bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_crash" "$P.img" 120 \
  "$F/crash.sh kurono.ext4.jbdstop=1" > "$P.bc" 2>&1
LC="$R/${WT}_${TAG}_crash.log"
grep -aq 'transaction committed and left uncheckpointed' "$LC" && grep -aq '\[ov\] CRASHSTATE' "$LC"; check "crash state left a committed uncheckpointed log" $?
cp --sparse=always "$P.img" "$P.crash.img"
extract_part "$P.crash.img" KURONO-DATA "$P.vol"
python3 - "$P.vol" <<'PY'
import struct, sys
f = open(sys.argv[1], 'rb'); f.seek(1024); sb = f.read(1024)
sys.exit(0 if (struct.unpack_from('<I', sb, 0x60)[0] & 4) else 1)
PY
check "RECOVER is set in the crashed superblock" $?
run() {   # NAME FLAGS [EXPECT_FULL]
    local name=$1 flags=$2 want=${3:-0}
    cp --sparse=always "$P.crash.img" "$P.$name.img"
    DOWN_RX='\[ov\] committed=' bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_$name" "$P.$name.img" 150 \
      "$F/check.sh $flags" > "$P.$name.boot" 2>&1
    local L="$R/${WT}_${TAG}_$name.log"
    grep -aE '\[datafs\]|\[ov\]' "$L" | tr -d '\0' | tail -12
    grep -aq '\[datafs\] Active: the mount table serves the volume' "$L"; check "$name: mounted read-write" $?
    grep -aq 'powering the machine off' "$L" && [ "$(panic_count "$L")" = 0 ]; check "$name: clean power off, no panic" $?
    if [ "$want" = 1 ]; then
        grep -aq 'overlay is full; replaying the crashed journal on the disk' "$L"; check "$name: fell back to replaying on the disk" $?
    fi
    ! grep -aq 'replay failed in ram' "$L"; check "$name: did not refuse the good journal" $?
    extract_part "$P.$name.img" KURONO-DATA "$P.$name.vol"
    debugfs -R 'stat /home/user/ov/committed' "$P.$name.vol" 2>/dev/null | grep -q 'Type: regular'; check "$name: committed file is there" $?
    python3 - "$P.$name.vol" <<'PY'
import struct, sys
f = open(sys.argv[1], 'rb'); f.seek(1024); sb = f.read(1024)
sys.exit(0 if not (struct.unpack_from('<I', sb, 0x60)[0] & 4) else 1)
PY
    check "$name: RECOVER cleared on the disk by the replay" $?
    e2fsck -fn "$P.$name.vol" > "$P.$name.fsck" 2>&1; r=$?; [ $r -eq 0 ] || head -8 "$P.$name.fsck"
    check "$name: e2fsck -fn rc=$r" $r
    rm -f "$P.$name.img"
}
run ovmax1 "kurono.datafs.ovmax=1" 1
run plain "" 0
# the hook is refused on a real disk (fakereal): no overlay-full fallback log
run real "kurono.datafs.ovmax=1 kurono.datafs.fakereal=1" 0
[ -n "${KEEP:-}" ] || rm -rf "$P.img" "$P.crash.img" "$P.vol" "$P".*.vol "$P".*.fsck "$P.serve" "$P".*
[ $FAILS = 0 ] && echo "ovram: PASS all ($WT $TAG)" || echo "ovram: FAIL $FAILS check(s) ($WT $TAG)"
[ $FAILS = 0 ]
