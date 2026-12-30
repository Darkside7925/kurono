#!/bin/bash
# qemu_ext4.sh KERNEL TAG SECS "boot flags" - boot a Kurono kernel with an ext4
# image attached as the AHCI disk, the way the ext4test/ext4bench/ext4replay
# runners expect it (src/kernel/kurono_kernel.cpp finds the volume by s_magic
# 0xEF53 on any block device, and refuses a non-qemu disk).
#
#   tools/lwext4/test/qemu_ext4.sh ../build/kurono_base.elf e4dev 90 "kurono.ext4test=1"
#
# env:
#   IMG=<ext4 image>   default: built here with ext4img.sh (the ext4test volume)
#   KEEP=1             keep runs/ext4_<TAG>.ext4.img (to e2fsck it afterwards)
#   SMP / MEM          default 4 / 3G, clamped like smoke.sh
#
# One VM at a time: holds the same flock smoke.sh uses. Serial log is
# $HOME/kw/runs/ext4_<TAG>.log.
set -u
KSRC=${1:?usage: qemu_ext4.sh KERNEL TAG SECS "flags"}
TAG=${2:?usage: qemu_ext4.sh KERNEL TAG SECS "flags"}
SECS=${3:-90}
XARGS=${4:-}
HERE=$(cd "$(dirname "$0")" && pwd)
RUNS=$HOME/kw/runs
SMP=${SMP:-4}; MEM=${MEM:-3G}
case "$SMP" in ''|*[!0-9]*) SMP=4 ;; esac
[ "$SMP" -ge 1 ] 2>/dev/null || SMP=4
[ "$SMP" -le 4 ] 2>/dev/null || SMP=4
case "$MEM" in 3G|3g|3072M) MEM=3072M ;; *) MEM=3072M ;; esac

[ -f "$KSRC" ] || { echo "qemu_ext4: KERNEL $KSRC not found" >&2; exit 1; }
mkdir -p "$RUNS"

# the ext4 volume: built once and reused, so a re-run tests the same image
# size. IMG=<image> skips the builder and boots that image instead (it can be
# any ext4 volume, e.g. a GPT disk with an ext4 partition for a shell-mount
# test), so the runner does not need a second copy of this script.
if [ -z "${IMG:-}" ]; then
    MASTER=$RUNS/ext4_${TAG}.master.img
    if [ ! -f "$MASTER" ] || [ "${IMG_REBUILD:-0}" = 1 ]; then
        rm -f "$MASTER"
        "$HERE/ext4img.sh" "$MASTER" 256M >/dev/null || { echo "qemu_ext4: ext4img.sh failed" >&2; exit 1; }
    fi
    IMG=$MASTER
fi
[ -f "$IMG" ] || { echo "qemu_ext4: IMG $IMG not found" >&2; exit 1; }

ISO_DIR=$RUNS/ext4_${TAG}.iso.d
ISO=$RUNS/ext4_${TAG}.iso
LOG=$RUNS/ext4_${TAG}.log
MON=$RUNS/ext4_${TAG}.mon

exec 9>"$RUNS/.vm.lock"
flock 9
echo "qemu_ext4: lock held, building iso"

rm -rf "$ISO_DIR"; mkdir -p "$ISO_DIR/boot/grub"
printf 'insmod all_video\ninsmod multiboot2\ninsmod efi_gop\ninsmod vbe\ninsmod gfxterm\nset gfxmode=auto\nterminal_output gfxterm\nset timeout=0\nset default=0\nmenuentry "t" {\n  set gfxpayload=keep\n  multiboot2 /boot/kurono_base.elf kurono.autologin=1 kurono.apthreads=1 %s\n  boot\n}\n' "$XARGS" > "$ISO_DIR/boot/grub/grub.cfg"
cp "$KSRC" "$ISO_DIR/boot/kurono_base.elf"
rm -f "$ISO"
grub-mkrescue -o "$ISO" "$ISO_DIR" >/dev/null 2>&1 || { echo "qemu_ext4: grub-mkrescue failed" >&2; rm -rf "$ISO_DIR"; exit 1; }
rm -rf "$ISO_DIR"

# private copies: the boot disk and the ext4 volume
BOOT=$RUNS/ext4_${TAG}.boot.img
cp --sparse=always "${DISK:-$HOME/kw/testdisk.img}" "$BOOT"
EXT4CP=$RUNS/ext4_${TAG}.ext4.img
cp --sparse=always "$IMG" "$EXT4CP"
rm -f "$LOG" "$MON"

qemu-system-x86_64 -M q35 -enable-kvm -cpu host -smp "$SMP" -m "$MEM" \
  -boot d -cdrom "$ISO" \
  -drive file="$BOOT",if=none,id=nv0,format=raw \
  -device nvme,drive=nv0,serial=kurono_ext4 \
  -device ich9-ahci,id=ahci \
  -drive file="$EXT4CP",if=none,id=sata0,format=raw \
  -device ide-hd,drive=sata0,bus=ahci.0 \
  -netdev user,id=n0 -device e1000,netdev=n0 \
  -device qemu-xhci,id=xh -device usb-kbd,bus=xh.0 -device usb-tablet,bus=xh.0 \
  -vga std -global VGA.vgamem_mb=64 -display none -no-reboot \
  -serial file:"$LOG" -monitor unix:"$MON",server,nowait \
  ${QX:-} >/dev/null 2>&1 &
QP=$!
echo "qemu_ext4: $TAG qemu pid $QP, running ${SECS}s"
( sleep "$SECS"; kill -9 "$QP" 2>/dev/null ) &
KILLER=$!
wait "$QP" 2>/dev/null
kill "$KILLER" 2>/dev/null; wait "$KILLER" 2>/dev/null
kill -9 "$QP" 2>/dev/null; wait "$QP" 2>/dev/null
rm -f "$ISO" "$MON"

[ -f "$LOG" ] || { echo "qemu_ext4: no serial log (qemu died early?)" >&2; exit 1; }
echo "qemu_ext4: $TAG done serial=$(wc -c <"$LOG") bytes"
echo "log: $LOG"
echo "ext4 image after the run: $EXT4CP"
if [ "${KEEP:-0}" != 1 ]; then rm -f "$BOOT"; fi
