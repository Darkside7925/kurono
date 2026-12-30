#!/bin/bash
# QEMU end-to-end test for the kernel ext4 formatter (kurono.mkfstest=1). Builds an NVMe test disk
# with a KURONO-LINUX GPT partition. mknvme.sh seeds it with an ext4 magic so the kernel's partition
# finder can locate it.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
WT=$(basename "$ROOT")
S=$HOME/kw; R=$S/runs
TAG=${TAG:-mkfstest}; SECS=${SECS:-150}
N=$R/${WT}_${TAG}.nvme.img
bash "$S/p7/ext4/mknvme.sh" "$WT" "$N" > "$N.mk.log" 2>&1 \
    || { echo "mknvme failed:"; tail -5 "$N.mk.log"; exit 1; }
read -r START SECT SSZ < "$N.part"
STOP_RX="MKFSTEST: (PASS|FAIL)" VM_SLOTS=${VM_SLOTS:-5} MEM=${MEM:-2G} \
    DISK=$N KERNEL=$ROOT/build/kurono_base.elf \
    bash "$S/smoke.sh" "${WT}_${TAG}" "$SECS" "kurono.mkfstest=1" >/dev/null 2>&1
L=$R/${WT}_${TAG}.log
echo "== serial (MKFSTEST) =="
grep -aE "MKFSTEST|\[mkfs\]|EXT4TEST:|EXT4BENCH:" "$L" | sed 's/^\[[0-9]*\] //' | cut -c1-170
echo "panics: $(grep -acE 'RAWEXC|KERNEL PANIC' "$L")"
FSIMG=$R/${WT}_${TAG}.part.img
rm -f "$FSIMG"
dd if="$N" of="$FSIMG" bs=512 skip="$START" count="$SECT" status=none
rm -f "$N"
e2fsck -fn "$FSIMG" > "$FSIMG.fsck" 2>&1
rc=$?
echo "e2fsck -fn rc=$rc"
grep -vE "^Pass|^e2fsck [0-9]" "$FSIMG.fsck" | head -20
rm -f "$FSIMG" "$FSIMG.fsck"
[ "$rc" = 0 ] || exit 1
grep -aq "MKFSTEST: PASS" "$L" || { echo "MKFSTEST: no PASS in serial log"; exit 1; }
echo "QEMU MKFSTEST: PASS"
