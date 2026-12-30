#!/bin/bash
# ovbig.sh WT [TAG] - 512 MB RAM, a sparse 130 GiB ext4 volume with a 256 MB
# journal and a Linux-made journal log over 20 MB. Kurono must replay it on the disk, mount
# read-write, find the files and leave e2fsck -fn clean. The big image is removed afterwards.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib.sh"
WT=${1:?usage: ovbig.sh WT [TAG]}; TAG=${2:-ovbig}; W=$(wt_dir "$WT"); P=$R/${WT}_${TAG}; FAILS=0
check() { if [ "$2" -eq 0 ]; then echo "ovbig: PASS $1"; else echo "ovbig: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
need sgdisk mkfs.fat mkfs.ext4 e2fsck dumpe2fs debugfs losetup mount umount mcopy truncate dd python3
rm -rf "$P".*; mkdir -p "$P.serve" "$P.mnt"
LO=""; LO2=""; LOV=""; MNT="$P.mnt"
cleanup() {
  [ -n "$LOV" ] && losetup -d "$LOV" 2>/dev/null || true
  [ -n "$LO2" ] && losetup -d "$LO2" 2>/dev/null || true
  [ -n "$LO" ] && losetup -d "$LO" 2>/dev/null || true
  mountpoint -q "$MNT" && umount "$MNT" 2>/dev/null || true
  rm -f "$P.img" "$P.cut" "$P.kroot" "$P.base" "$P".img.* "$P".base.*
  rm -rf "$MNT"
}
trap cleanup EXIT
# KURONO root skeleton from mkdisk, then a 130 GiB GPT disk
PACK="${PACKDIR:-$W/build/pack}" DEVKIT=0 PARTSZ_MB=512 DATA_MB=200 KFS=0 bash "$HERE/mkdisk.sh" "$P.base" nvme datafs > "$P.mk" 2>&1 || die "mkdisk, see $P.mk"
KSECT=$((512 * 2048)); DSECT=$((130 * 1024 * 1024 * 1024 / 512))
DSTART=$((2048 + KSECT)); TOTAL=$((DSTART + DSECT + 2048))
truncate -s $((TOTAL * 512)) "$P.img"
sgdisk -o -n "1:2048:+$KSECT" -t 1:0700 -c 1:KURONO -n "2:$DSTART:+$DSECT" -t 2:8300 -c 2:KURONO-DATA "$P.img" > /dev/null || die sgdisk
DGUID=$(sgdisk -i 2 "$P.img" | awk -F': ' '/unique GUID/ { print tolower($2) }' | tr -d ' ')
dd if="$P.base" of="$P.kroot" bs=1M skip=1 count=512 status=none
export MTOOLS_SKIP_CHECK=1
printf 'fs=ext4\r\npart=%s\r\nstate=ready\r\njournal=1\r\n' "$DGUID" > "$P.cfg"
mcopy -o -i "$P.kroot" "$P.cfg" ::DATAFS.CFG || die "mcopy DATAFS.CFG"
dd if="$P.kroot" of="$P.img" bs=1M seek=1 conv=notrunc status=none
# 130 GiB sparse ext4 with a 256 MB journal
LO=$(losetup --find --show --offset $((DSTART * 512)) --sizelimit $((DSECT * 512)) "$P.img") || die "losetup data"
mkfs.ext4 -F -q -b 4096 -O ^orphan_file -J size=256 -i 65536 -L KURONO-DATA "$LO" || die "mkfs.ext4 130G"
mount "$LO" "$MNT" || die "mount loop"
mkdir -p "$MNT/home/user" "$MNT/etc" "$MNT/root" "$MNT/apps" "$MNT/opt" "$MNT/var" "$MNT/srv"
printf 'BIGOK' > "$MNT/home/user/ovmark.txt"
printf 'LOADOK' > "$MNT/home/user/loadtest.txt"
sync
# a metadata load, then the filesystem is stopped dead with its log on the disk and nothing
# checkpointed: a copy of a live mount is not one moment in time and tore the log
python3 - "$MNT" <<'PY' || die "load"
import fcntl, os, struct, sys, time
root = sys.argv[1]
for d in range(40): os.makedirs(os.path.join(root, "load", "d%03d" % d), exist_ok=True)
t0 = time.time(); i = 0
while time.time() - t0 < 12:
    open(os.path.join(root, "load", "d%03d" % (i % 40), "f%06d_%s" % (i, "x" * 80)), "wb").close(); i += 1
fd = os.open(root, os.O_RDONLY)
fcntl.ioctl(fd, 0x8004587D, struct.pack("I", 1))   # EXT4_IOC_SHUTDOWN, log flushed
PY
umount "$MNT"
dumpe2fs -h "$LO" > "$P.dump" 2>/dev/null || true
debugfs -R 'logdump -a' "$LO" > "$P.dlog" 2>/dev/null || true
blocks=$(grep -c 'logged at journal block' "$P.dlog" || true)
ok=0; grep -q 'needs_recovery' "$P.dump" && [ "${blocks:-0}" -gt 5120 ] && ok=1
[ "$ok" = 1 ]; check "a stopped volume has needs_recovery and >20 MB of journal transactions ($(( ${blocks:-0} * 4096 )) bytes)" $?
grep -q 'Total journal size: *256M' "$P.dump"; check "dumpe2fs shows a 256 MB journal" $?
echo "  $(grep -E 'Filesystem features|Filesystem state|Total journal size' "$P.dump" | tr '\n' ' ')"
echo "  journal blocks in logdump: $blocks ($((blocks * 4096)) bytes)"
grep -q 'needs_recovery' "$P.dump"; check "dumpe2fs proves needs_recovery" $?
[ "${blocks:-0}" -gt 5120 ]; check "debugfs logdump has >20 MB of transaction blocks" $?
losetup -d "$LO"; LO=""; mv "$P.img" "$P.cut"
# boot Kurono with 512 MB RAM and the 130 GiB cut disk
cat > "$P.serve/check.sh" <<'EOS'
#!/busybox sh
A=$(cat /home/user/ovmark.txt 2>/dev/null)
B=$(cat /home/user/loadtest.txt 2>/dev/null)
echo "[ovbig] MARK=$A LOAD=$B" > /dev/kmsg
EOS
read -r SPID PORT <<< "$(serve_start "$P.serve" "$R/.srv.$$.port")"; trap 'kill $SPID 2>/dev/null; cleanup' EXIT
MEM=512M DOWN_RX='\[ovbig\] MARK=' bash "$HERE/boot.sh" "$WT" "${WT}_${TAG}_boot" "$P.cut" 240 \
  "kurono.datafs.fakereal=1 kurono.boot.nodecide=1 kurono.apthreads=1 kurono.ken.enforce=0 kurono.gui.script=http://10.0.2.2:$PORT/check.sh" > "$P.boot" 2>&1
L="$R/${WT}_${TAG}_boot.log"
grep -aE '\[datafs\]|\[ovbig\]|overlay|powering' "$L" | tr -d '\0' | tail -20
grep -aq '\[datafs\] mounted KURONO-DATA read-write' "$L" && grep -aq '\[datafs\] Active: the mount table serves the volume' "$L"; check "mounted read-write and served" $?
grep -aq '\[ovbig\] MARK=BIGOK LOAD=LOADOK' "$L"; check "files are there after the disk replay" $?
[ "$(panic_count "$L")" = 0 ]; check "no panic" $?
# e2fsck -fn on the replayed partition
LOV=$(losetup --find --show --offset $((DSTART * 512)) --sizelimit $((DSECT * 512)) "$P.cut") || die "losetup verify"
e2fsck -fn "$LOV" > "$P.fsck" 2>&1; r=$?; [ $r -eq 0 ] || head -12 "$P.fsck"
check "e2fsck -fn on the replayed 130 GiB volume rc=$r" $r
losetup -d "$LOV"; LOV=""
rm -f "$P.img" "$P.cut" "$P.kroot" "$P.base"
[ $FAILS = 0 ] && echo "ovbig: PASS all ($WT $TAG)" || echo "ovbig: FAIL $FAILS check(s) ($WT $TAG)"
[ $FAILS = 0 ]
