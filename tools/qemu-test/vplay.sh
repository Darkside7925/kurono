#!/bin/bash
# vplay.sh TAG KERNEL.elf CLIP.kvid SECS ["extra kernel flags"]
# boots KERNEL in QEMU/KVM on a throw-away disk whose KURONO FAT32 partition holds CLIP as
# SSSTIK.KVD, runs `playvideo` (the ring-3 media player on /home/user/Videos/ssstik.kvid) and
# leaves the serial log in $OUT/TAG.log. the player prints [vplay] lines every 5 s
# (decode ms, drops, presented fps, a/v drift). env: OUT (work dir), SMP (4), MEM (4G),
# SHOT=1 takes a screendump at the end. kills qemu by pid only.
set -u
TAG=$1; KERNEL=$2; CLIP=$3; SECS=${4:-60}; XF=${5:-}
OUT=${OUT:-/tmp/claude-1000/kt}; mkdir -p $OUT
IMG=$OUT/$TAG.img; ISO=$OUT/$TAG.iso; LOG=$OUT/$TAG.log
SZ=$(( $(stat -c %s "$CLIP") / 1048576 + 128 ))
rm -f $IMG; truncate -s $((SZ + 80))M $IMG
sgdisk -o -n 1:2048:+64M -t 1:0700 -n 2:0:0 -t 2:0700 $IMG >/dev/null
P2=$(sgdisk -i 2 $IMG | awk '/First sector/{print $3}'); P2N=$(sgdisk -i 2 $IMG | awk '/Partition size/{print $3}')
mkfs.fat -F32 -n KURONO --offset $P2 $IMG $((P2N / 2)) >/dev/null
mcopy -i $IMG@@$((P2*512)) "$CLIP" ::SSSTIK.KVD
mkdir -p $OUT/iso_$TAG/boot/grub
printf 'insmod all_video\ninsmod multiboot2\ninsmod efi_gop\ninsmod vbe\ninsmod gfxterm\nset gfxmode=%s\nterminal_output gfxterm\nset timeout=0\nset default=0\nmenuentry "t" {\n  set gfxpayload=keep\n  multiboot2 /boot/kurono_base.elf kurono.autologin=1 kurono.apthreads=1 kurono.gui.run=playvideo %s\n  boot\n}\n' "${GFX:-1920x1080}" "$XF" > $OUT/iso_$TAG/boot/grub/grub.cfg
cp $KERNEL $OUT/iso_$TAG/boot/kurono_base.elf
grub-mkrescue -o $ISO $OUT/iso_$TAG >/dev/null 2>&1
rm -rf $OUT/iso_$TAG
rm -f $LOG
qemu-system-x86_64 -enable-kvm -cpu host -smp ${SMP:-4} -m ${MEM:-4G} -boot d -cdrom $ISO \
  -drive file=$IMG,if=none,id=nv0,format=raw -device nvme,drive=nv0,serial=vp01 \
  -netdev user,id=n0 -device e1000,netdev=n0 \
  -device qemu-xhci,id=xh -device usb-kbd,bus=xh.0 -device usb-tablet,bus=xh.0 \
  -vga std -global VGA.vgamem_mb=64 -display none -no-reboot -serial file:$LOG \
  -monitor unix:$OUT/$TAG.mon,server,nowait >/dev/null 2>&1 &
QP=$!
for i in $(seq 1 $((SECS*2))); do sleep 0.5; kill -0 $QP 2>/dev/null || break; done
if [ -n "${SHOT:-}" ]; then echo "screendump $OUT/$TAG.ppm" | socat - UNIX-CONNECT:$OUT/$TAG.mon >/dev/null 2>&1; sleep 1; fi
kill -9 $QP 2>/dev/null; wait $QP 2>/dev/null
rm -f $ISO $IMG
echo "$TAG done serial=$(wc -c <$LOG)"
