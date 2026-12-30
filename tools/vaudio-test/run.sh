#!/bin/bash
# run.sh TAG ELF SECS [extra kernel args]
T=${T:-/tmp/vaudio-test}   # work dir: disk.img (KURONO fat32 with DEBIAN.IMG, built by kw/scratch/debaudio/mkdisk.sh) lives here
TAG=$1; ELF=$2; SECS=$3; XA=${4:-}
mkdir -p $T/iso_$TAG/boot/grub
cp $ELF $T/iso_$TAG/boot/kurono_base.elf
printf 'insmod all_video\ninsmod multiboot2\ninsmod efi_gop\ninsmod vbe\nset gfxmode=1024x768\nterminal_output gfxterm\nset timeout=0\nset default=0\nmenuentry "t" {\n  set gfxpayload=keep\n  multiboot2 /boot/kurono_base.elf kurono.autologin=1 kurono.diskguard=1 kurono.vmlog=1 "kurono.gui.run=vm start debian" %s\n  boot\n}\n' "$XA" > $T/iso_$TAG/boot/grub/grub.cfg
grub-mkrescue -o $T/$TAG.iso $T/iso_$TAG >/dev/null 2>&1; rm -rf $T/iso_$TAG
D=$T/run_$TAG.img; cp --sparse=always $T/disk.img $D
rm -f $T/$TAG.log $T/$TAG.wav
qemu-system-x86_64 -enable-kvm -cpu host -smp 4 -m ${MEMG:-6G} ${PRE:-} -boot d -cdrom $T/$TAG.iso \
  -drive file=$D,if=none,id=nv0,format=raw -device nvme,drive=nv0,serial=krnvm \
  -netdev user,id=n0 -device e1000,netdev=n0 \
  -device intel-hda -device hda-output,audiodev=snd -audiodev wav,id=snd,path=$T/$TAG.wav \
  -vga std -display none -no-reboot -serial file:$T/$TAG.log -monitor none >/dev/null 2>$T/$TAG.err &
QP=$!
for i in $(seq 1 $((SECS*2))); do sleep 0.5; kill -0 $QP 2>/dev/null || break; grep -q "ALLDONE" $T/$TAG.log 2>/dev/null && { sleep 3; break; }; done
kill -9 $QP 2>/dev/null; wait $QP 2>/dev/null
rm -f $T/$TAG.iso $D
echo done $TAG
