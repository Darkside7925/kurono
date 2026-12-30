#!/bin/bash
# lrun.sh TAG KERNEL DISK [OPTS] [RAW] [SECS]
#
#   TAG     run label (log + image names under $HOME/kw/runs)
#   KERNEL  alpine | 612 (which vmlinuz; see build.sh)
#   DISK    sata | nvme
#   OPTS    ext4 mount options for the guest, e.g. "sync" (default: none)
#   RAW     1 = raw-device phases only (default 0)
#   SECS    qemu watchdog, default 600
#
# Builds a fresh 1 GB image (tools/lwext4/test/ext4img.sh, the same recipe the
# Kurono bench uses), boots the kernel + initramfs on it inside one of the
# box-wide VM slots, prints the [EXT4BENCH] lines, then e2fsck -fn (rc + report)
# and e2fsck -fy. Never touches a real disk: everything lives in runs/.
# Env: E4SIZE=1G, E4CACHE=writeback, MEM=2G, SMP=4 (match the Kurono rig),
# VM_SLOTS=5, KEEP=1 keeps the image.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
WT=$(cd "$HERE/../../../.." && pwd)
TAG=${1:?TAG KERNEL DISK [OPTS] [RAW] [SECS]}
KERNEL=${2:-alpine}
DISK=${3:-sata}
OPTS=${4:-}
RAW=${5:-0}
SECS=${6:-600}
R=$HOME/kw/runs
I=$R/linuxref-$TAG.img
LOG=$R/linuxref-$TAG.log
INITRD=$R/linuxref-initrd-$KERNEL.cpio.gz

case $KERNEL in
alpine) K=$HOME/kw/wt/ext4-lead/Alpine/vmlinuz-virt ;;
612)    K=$HOME/kw/warmswitch/linux-6.12.99/arch/x86/boot/bzImage ;;
*) echo "lrun: kernel?"; exit 1 ;;
esac
[ -f "$K" ] || { echo "lrun: kernel $K missing"; exit 1; }
bash "$HERE/build.sh" "$KERNEL" >/dev/null || { echo "lrun: build failed"; exit 1; }

# IMG=<path> runs the bench on a volume the caller already built (the LKL
# comparison uses the identical lklvol.ext4); otherwise a fresh ext4img.sh image
KEEPIMG=0
if [ -n "${IMG:-}" ]; then I=$IMG; KEEPIMG=1
else bash "$WT/tools/lwext4/test/ext4img.sh" "$I" "${E4SIZE:-1G}" >/dev/null 2>&1 || { echo "lrun: ext4img failed"; exit 1; }; fi

case $DISK in
sata) QD="-drive file=$I,if=none,id=s0,format=raw,cache=${E4CACHE:-writeback} -device ahci,id=ah -device ide-hd,drive=s0,bus=ah.0"
      DEV=/dev/sda ;;
nvme) QD="-drive file=$I,if=none,id=s0,format=raw,cache=${E4CACHE:-writeback} -device nvme,serial=e4linuxref,drive=s0"
      DEV=/dev/nvme0n1 ;;
*) echo "lrun: disk?"; exit 1 ;;
esac

ARGS="console=ttyS0 panic=-1 e4.dev=$DEV"
[ -n "$OPTS" ] && ARGS="$ARGS e4.opts=$OPTS"
[ "$RAW" = 1 ] && ARGS="$ARGS e4.raw=1"
[ "${LKL:-0}" = 1 ] && ARGS="$ARGS e4.lkl=1"

# one of the VM slots box-wide (same flock files smoke.sh uses; the rig now
# opens slots 0..4 for ext4 runs, VM_SLOTS=5, 2G each)
VM_SLOTS=${VM_SLOTS:-5}
slot=""
while [ -z "$slot" ]; do
    for i in $(seq 0 $((VM_SLOTS - 1))); do
        exec 9>"$R/.vm.lock.$i"
        if flock -n 9; then slot=$i; break; fi
        exec 9>&-
    done
    [ -n "$slot" ] || sleep 5
done
echo "lrun: $TAG kernel=$KERNEL disk=$DISK opts=${OPTS:-none} raw=$RAW slot=$slot"

rm -f "$LOG"
timeout "$SECS" qemu-system-x86_64 -enable-kvm -cpu host -smp "${SMP:-4}" -m "${MEM:-2G}" \
    -kernel "$K" -initrd "$INITRD" -append "$ARGS" \
    -nographic -no-reboot -monitor none -display none \
    $QD > "$LOG" 2>&1
echo "lrun: qemu exit=$? log=$LOG"

grep -aE '^\[EXT4BENCH\]|^E4L:|EXT4BENCH: PASS|Kernel panic' "$LOG" | cut -c1-200
echo "panics: $(grep -acE 'Kernel panic|RAWEXC' "$LOG")"
e2fsck -fn "$I" > "$I.fsck" 2>&1; echo "e2fsck -fn rc=$?"
grep -vE "^Pass|^e2fsck [0-9]" "$I.fsck" | head -20
e2fsck -fy "$I" > "$I.fsck" 2>&1; echo "e2fsck -fy rc=$?"
rm -f "$I.fsck"
[ -n "${KEEP:-}" ] || [ "$KEEPIMG" = 1 ] || rm -f "$I"
