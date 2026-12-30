#!/bin/bash
# vmrun.sh TAG SECS "kernel extra args": boot kurono under qemu+kvm (nested vt-x), serial to TAG.log
# env: DISK (raw nvme disk), MEM, SMP, ELF, EXTRA (more qemu args), KEEP=1 (do not kill other kw_alp qemus)
cd $HOME/kw/kw_alp/rig || exit 1
TAG=$1; SECS=${2:-120}; XARGS=$3
if [ "$KEEP" != 1 ]; then
  for f in ./*.pid; do [ -f "$f" ] && kill -9 "$(cat "$f")" 2>/dev/null; rm -f -- "$f"; done
  sleep 1
fi
mkdir -p "./iso_$TAG/boot/grub"
cp "${ELF:-$HOME/kw/kw_alp/build/kurono_base.elf}" "./iso_$TAG/boot/kurono_base.elf"
printf 'insmod all_video\ninsmod multiboot2\ninsmod efi_gop\ninsmod vbe\nset gfxmode=1280x800\nterminal_output gfxterm\nset timeout=0\nset default=0\nmenuentry "t" {\n  set gfxpayload=keep\n  multiboot2 /boot/kurono_base.elf kurono.autologin=1 %s\n  boot\n}\n' "$XARGS" > "./iso_$TAG/boot/grub/grub.cfg"
grub-mkrescue -o "./$TAG.iso" "./iso_$TAG" >/dev/null 2>&1
rm -rf -- "./iso_$TAG"
rm -f -- "./$TAG.log" "./$TAG.qmp"
qemu-system-x86_64 -name "kw_alp_$TAG" -enable-kvm -cpu host -smp "${SMP:-4}" -m "${MEM:-6G}" -boot d -cdrom "./$TAG.iso" \
  ${DISK:+-drive file=$DISK,if=none,id=nv0,format=raw -device nvme,drive=nv0,serial=krnvm} \
  -netdev user,id=n0 -device e1000,netdev=n0 \
  -vga std -display none -no-reboot -serial "file:./$TAG.log" -qmp "unix:./$TAG.qmp,server,nowait" ${EXTRA:-} 2>"./$TAG.err" &
QP=$!; echo $QP > "./$TAG.pid"
nohup bash -c "sleep $SECS; kill -9 $QP 2>/dev/null" >/dev/null 2>&1 &
echo "qemu pid $QP"
