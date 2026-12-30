#!/bin/bash
# usage: run.sh TAG [extra qemu args]   uses stick.img + disk image $DISK (default test disk)
W=/mnt/sda4/kw/realhw
TAG=$1; shift
DISK=${DISK:-$W/disk.img}
STICK=${STICK:-$W/stick.img}
rm -f $W/$TAG.log $W/$TAG.mon $W/$TAG.qmp
exec qemu-system-x86_64 -enable-kvm -machine q35 -cpu host -m ${MEM:-4G} -smp ${SMP:-4} \
  -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \
  -drive if=pflash,format=raw,file=$W/${VARS:-vars.fd} \
  -device qemu-xhci,id=xhci -drive if=none,id=stick,format=raw,file=$STICK -device usb-storage,bus=xhci.0,drive=stick,bootindex=1 \
  -drive if=none,id=d0,format=raw,file=$DISK,cache=writeback,discard=unmap,detect-zeroes=unmap -device nvme,serial=kuronotest0,drive=d0 \
  -device usb-tablet,bus=xhci.0 -device usb-kbd,bus=xhci.0 \
  ${VGA:--vga std} -display none -serial file:$W/$TAG.log -no-reboot \
  -monitor unix:$W/$TAG.mon,server,nowait -qmp unix:$W/$TAG.qmp,server,nowait \
  -device e1000,netdev=n0 -netdev user,id=n0 "$@"
