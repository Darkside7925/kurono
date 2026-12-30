#!/bin/bash
# qemu_fat32.sh KERNEL TAG SECS "boot flags" - boot a Kurono kernel with a raw FAT32 image attached as
# the AHCI disk, for kurono.fat32bench=1 (the FAT32 leg of the ext4/KFS/FAT32 comparison).
# tools/lwext4/test/qemu_fat32.sh ../build/kurono_base.elf f32b 150 "kurono.fat32bench=1" The image is
# a throwaway 256 MB mkfs.vfat FAT32 volume;
set -u
KSRC=${1:?usage: qemu_fat32.sh KERNEL TAG SECS "flags"}
TAG=${2:?usage: qemu_fat32.sh KERNEL TAG SECS "flags"}
SECS=${3:-150}
XARGS=${4:-}
RUNS=$HOME/kw/runs
SMP=${SMP:-4}; MEM=${MEM:-3G}
case "$SMP" in ''|*[!0-9]*) SMP=4 ;; esac
[ "$SMP" -ge 1 ] 2>/dev/null || SMP=4
[ "$SMP" -le 4 ] 2>/dev/null || SMP=4
MEM=3072M   # a small machine; the benchmark needs the 64 MB of heap buffers

[ -f "$KSRC" ] || { echo "qemu_fat32: KERNEL $KSRC not found" >&2; exit 1; }
command -v mkfs.vfat >/dev/null || { echo "qemu_fat32: mkfs.vfat missing" >&2; exit 1; }
mkdir -p "$RUNS"

MASTER=$RUNS/fat32_${TAG}.master.img
if [ ! -f "$MASTER" ] || [ "${IMG_REBUILD:-0}" = 1 ]; then
    rm -f "$MASTER"
    # 512 MB keeps the cluster count above the FAT32 minimum with 4 KiB
    # clusters, so the volume is one Windows would also accept.
    truncate -s 512M "$MASTER" || { echo "qemu_fat32: truncate failed" >&2; exit 1; }
    # 4 KiB clusters: the usual FAT32 cluster size for a volume this small, so
    # the 32 MB sequential file is not tested against 512-byte clusters.
    mkfs.vfat -F 32 -s 8 -n FATBENCH "$MASTER" >/dev/null || { echo "qemu_fat32: mkfs.vfat failed" >&2; exit 1; }
fi

ISO_DIR=$RUNS/fat32_${TAG}.iso.d
ISO=$RUNS/fat32_${TAG}.iso
LOG=$RUNS/fat32_${TAG}.log
MON=$RUNS/fat32_${TAG}.mon

exec 9>"$RUNS/.vm.lock"
flock 9
echo "qemu_fat32: lock held, building iso"

rm -rf "$ISO_DIR"; mkdir -p "$ISO_DIR/boot/grub"
printf 'insmod all_video\ninsmod multiboot2\ninsmod efi_gop\ninsmod vbe\ninsmod gfxterm\nset gfxmode=auto\nterminal_output gfxterm\nset timeout=0\nset default=0\nmenuentry "t" {\n  set gfxpayload=keep\n  multiboot2 /boot/kurono_base.elf kurono.autologin=1 kurono.apthreads=1 %s\n  boot\n}\n' "$XARGS" > "$ISO_DIR/boot/grub/grub.cfg"
cp "$KSRC" "$ISO_DIR/boot/kurono_base.elf"
rm -f "$ISO"
grub-mkrescue -o "$ISO" "$ISO_DIR" >/dev/null 2>&1 || { echo "qemu_fat32: grub-mkrescue failed" >&2; rm -rf "$ISO_DIR"; exit 1; }
rm -rf "$ISO_DIR"

BOOT=$RUNS/fat32_${TAG}.boot.img
cp --sparse=always "${DISK:-$HOME/kw/testdisk.img}" "$BOOT"
F32CP=$RUNS/fat32_${TAG}.fat32.img
cp --sparse=always "$MASTER" "$F32CP"
rm -f "$LOG" "$MON"

qemu-system-x86_64 -M q35 -enable-kvm -cpu host -smp "$SMP" -m "$MEM" \
  -boot d -cdrom "$ISO" \
  -drive file="$BOOT",if=none,id=nv0,format=raw \
  -device nvme,drive=nv0,serial=kurono_f32 \
  -device ich9-ahci,id=ahci \
  -drive file="$F32CP",if=none,id=sata0,format=raw \
  -device ide-hd,drive=sata0,bus=ahci.0 \
  -netdev user,id=n0 -device e1000,netdev=n0 \
  -device qemu-xhci,id=xh -device usb-kbd,bus=xh.0 -device usb-tablet,bus=xh.0 \
  -vga std -global VGA.vgamem_mb=64 -display none -no-reboot \
  -serial file:"$LOG" -monitor unix:"$MON",server,nowait \
  ${QX:-} >/dev/null 2>&1 &
QP=$!
echo "qemu_fat32: $TAG qemu pid $QP, running ${SECS}s"
( sleep "$SECS"; kill -9 "$QP" 2>/dev/null ) &
KILLER=$!
wait "$QP" 2>/dev/null
kill "$KILLER" 2>/dev/null; wait "$KILLER" 2>/dev/null
kill -9 "$QP" 2>/dev/null; wait "$QP" 2>/dev/null
rm -f "$ISO" "$MON"

[ -f "$LOG" ] || { echo "qemu_fat32: no serial log (qemu died early?)" >&2; exit 1; }
echo "qemu_fat32: $TAG done serial=$(wc -c <"$LOG") bytes"
echo "log: $LOG"
if [ "${KEEP:-0}" != 1 ]; then rm -f "$BOOT"; fi
