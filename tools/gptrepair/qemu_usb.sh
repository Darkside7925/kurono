#!/bin/bash
# qemu_usb.sh [OUTDIR] - recovery repair on a USB mass storage disk (primary damaged)
set -u
MYHERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$MYHERE/../.." && pwd)
. "$ROOT/tools/datafs/lib.sh"
OUTDIR=${1:-${SHOTS:-/tmp/kurono/gptfix/shots}}
W=${W:-$ROOT}
R=$HOME/kw/runs
TAG=gp_usb_rec
BASE=$R/$TAG.base.img
DISK=$R/$TAG.img
LOG=$R/$TAG.log
MON=$R/$TAG.mon
QMP=$R/$TAG.qmp
ISO=$R/$TAG.iso
ISO_DIR=$R/$TAG.iso.d
mkdir -p "$OUTDIR"
FAILS=0
check() { if [ "$2" -eq 0 ]; then echo "qemu_usb: PASS $1"; else echo "qemu_usb: FAIL $1"; FAILS=$((FAILS + 1)); fi; }
wait_log() { local i n=$(( $2 * 2 )); for i in $(seq 1 "$n"); do grep -aqE "$1" "$LOG" 2>/dev/null && return 0; sleep 0.5; done; return 1; }
snap() { python3 "$MYHERE/drive.py" snap "$MON" "$OUTDIR/$1"; }
sq() { python3 "$MYHERE/drive.py" quit "$QMP" >/dev/null 2>&1 || true; }
need sgdisk python3 qemu-system-x86_64 grub-mkrescue
rm -f "$BASE" "$DISK" "$LOG" "$MON" "$QMP" "$ISO"
rm -rf "$ISO_DIR"
bash "$MYHERE/mkowner.sh" "$BASE" >/dev/null || { echo "qemu_usb: mkowner failed"; exit 1; }
cp --sparse=always "$BASE" "$DISK"
python3 - "$DISK" <<'PYD'
import sys
p=sys.argv[1]
with open(p,'r+b') as f: f.seek(512); f.write(b'\0'*512)
PYD
BASE_HASH=$(python3 "$MYHERE/hashimg.py" "$BASE")
mkdir -p "$ISO_DIR/boot/grub"
printf 'insmod all_video\ninsmod multiboot2\ninsmod efi_gop\ninsmod vbe\ninsmod gfxterm\nset gfxmode=auto\nterminal_output gfxterm\nset timeout=0\nset default=0\nmenuentry "r" {\n  set gfxpayload=keep\n  multiboot2 /boot/kurono_base.elf kurono.autologin=1 kurono.apthreads=1 kurono.boot.nodecide=1 kurono.mode=recovery kurono.recovery.page=disks\n  boot\n}\n' > "$ISO_DIR/boot/grub/grub.cfg"
cp "$W/build/kurono_base.elf" "$ISO_DIR/boot/kurono_base.elf"
grub-mkrescue -o "$ISO" "$ISO_DIR" >/dev/null 2>&1 || { echo "qemu_usb: grub-mkrescue failed"; exit 1; }
rm -rf "$ISO_DIR"
vm_slot_acquire
qemu-system-x86_64 -enable-kvm -cpu host -smp 4 -m 2G -boot d -cdrom "$ISO" \
    -device qemu-xhci,id=xh \
    -drive "if=none,id=ud0,format=raw,file=$DISK" -device "usb-storage,bus=xh.0,drive=ud0" \
    -device usb-kbd,bus=xh.0 -device usb-tablet,bus=xh.0 \
    -netdev user,id=n0 -device e1000,netdev=n0 \
    -vga std -global VGA.vgamem_mb=64 -display none -no-reboot -serial "file:$LOG" \
    -monitor "unix:$MON,server,nowait" -qmp "unix:$QMP,server,nowait" >/dev/null 2>&1 &
QP=$!
wait_log '\[recovery\] home screen reached' 60 || { echo "qemu_usb: recovery did not start"; kill -9 "$QP" 2>/dev/null; exit 1; }
sleep 1
python3 "$MYHERE/drive.py" key "$QMP" down ret
wait_log '\[gptrepair\] inspect sda: primary damaged' 20 || { echo "qemu_usb: usb inspect not seen"; sq; exit 1; }
sleep 1
snap "usb_recovery_choose.png"
python3 "$MYHERE/drive.py" key "$QMP" ret
sleep 1
snap "usb_recovery_confirm.png"
python3 "$MYHERE/drive.py" key "$QMP" ret
sleep 1
python3 "$MYHERE/drive.py" key "$QMP" down ret
wait_log '\[gptrepair\] repaired sda: primary damaged' 20 || { echo "qemu_usb: usb repair failed"; sq; exit 1; }
sleep 1
snap "usb_recovery_result.png"
sq
wait "$QP" 2>/dev/null
sgdisk --verify "$DISK" > "$R/$TAG.verify" 2>&1
grep -q 'No problems found' "$R/$TAG.verify"; check "usb: sgdisk verify clean" $?
AFTER_HASH=$(python3 "$MYHERE/hashimg.py" "$DISK")
[ "$AFTER_HASH" = "$BASE_HASH" ]; check "usb: repaired to the good table" $?
grep -aq '\[gptrepair\] repaired sda: primary damaged' "$LOG"; check "usb: repair ran (sda)" $?
[ "$(panic_count "$LOG")" = 0 ]; check "usb: no panic" $?
rm -f "$ISO"
if [ "$FAILS" -eq 0 ]; then echo "qemu_usb: PASS"; exit 0; else echo "qemu_usb: FAIL $FAILS"; exit 1; fi
