#!/bin/bash
# run_inst.sh TAG [qemu args]  boots DISK from nvme only (OVMF), no stick
W=/mnt/sda4/kw/realhw
TAG=$1; shift
DISK=${DISK:-$W/disk.run}
rm -f $W/$TAG.log $W/$TAG.mon $W/$TAG.qmp
cp /usr/share/OVMF/OVMF_VARS_4M.fd $W/vars_inst.fd
exec qemu-system-x86_64 -enable-kvm -machine q35 -cpu host -m ${MEM:-4G} -smp ${SMP:-4} \
  -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \
  -drive if=pflash,format=raw,file=$W/vars_inst.fd \
  -device qemu-xhci,id=xhci \
  -drive if=none,id=d0,format=raw,file=$DISK,cache=writeback,discard=unmap,detect-zeroes=unmap -device nvme,serial=kuronotest0,drive=d0,bootindex=1 \
  -device usb-tablet,bus=xhci.0 -device usb-kbd,bus=xhci.0 \
  ${VGA:--vga std} -display none -serial file:$W/$TAG.log -no-reboot \
  -monitor unix:$W/$TAG.mon,server,nowait -qmp unix:$W/$TAG.qmp,server,nowait \
  -device e1000,netdev=n0 -netdev user,id=n0 "$@"
