#!/bin/bash
# run_local.sh TAG [extra qemu args] - a copy of run.sh for this machine.
# $W is the work dir. STICK is the boot medium (the setup ESP image), DISK the nvme under test.
# At most -m 3G -smp 4, so the test machine can be shared.
set -u
W=${W:?set W to the rig work dir}
TAG=$1; shift
DISK=${DISK:-$W/disk.img}
STICK=${STICK:-$W/stick.img}
[ -f "$DISK" ] || { echo "run_local: no DISK $DISK"; exit 1; }
MEM=${MEM:-3G}; SMP=${SMP:-4}
exec 9>"$HOME/kw/runs/.vm.lock"
flock 9
rm -f "$W/$TAG.log" "$W/$TAG.mon" "$W/$TAG.qmp"
[ -f "$W/vars.fd" ] || cp /usr/share/OVMF/OVMF_VARS_4M.fd "$W/vars.fd"
exec qemu-system-x86_64 -enable-kvm -machine q35 -cpu host -m $MEM -smp $SMP \
  -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \
  -drive if=pflash,format=raw,file="$W/vars.fd" \
  -device qemu-xhci,id=xhci \
  -drive if=none,id=stick,format=raw,file="$STICK" -device usb-storage,bus=xhci.0,drive=stick,bootindex=1 \
  -drive if=none,id=d0,format=raw,file="$DISK",cache=writeback,discard=unmap,detect-zeroes=unmap \
  -device nvme,serial=kuronotest0,drive=d0 \
  -device usb-tablet,bus=xhci.0 -device usb-kbd,bus=xhci.0 \
  ${VGA:--vga std} -display none -serial file:"$W/$TAG.log" -no-reboot \
  -monitor unix:"$W/$TAG.mon",server,nowait -qmp unix:"$W/$TAG.qmp",server,nowait \
  -device e1000,netdev=n0 -netdev user,id=n0 "$@"
