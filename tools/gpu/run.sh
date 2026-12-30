#!/bin/bash
# run.sh TAG SECS LIST ["boot flags"] - boot kurono with a virtio-gpu 3d device and run a list of
# gl programs from the data volume (kurono.gltest=1, src/linux/gpu_test.cpp).
#
#   KERNEL=<kurono_base.elf>  DISK=<disk from mkgpudisk.sh>  MEM=2G  SMP=4
#   XNS="<wrapper>"           command prefix that gives qemu an x server with gl
#   GPU="virtio-gpu-gl-pci"   device, or "none"; GPUARGS=",blob=on,..." appended
#   SHOT="s1 s2 ..."          screendump after that many seconds -> TAG.<s>.ppm
#   KEEP=1                    keep the disk copy
# the software renderer of the host draws, so this checks correctness, not speed.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
TAG=${1:?usage: run.sh TAG SECS LIST [flags]}; SECS=${2:?secs}; LIST=${3:?list}; XARGS=${4:-}
RUNS=${RUNS:-$HOME/kw/runs}
KERNEL=${KERNEL:?set KERNEL}; DISK=${DISK:?set DISK}
MEM=${MEM:-2G}; SMP=${SMP:-4}; GPU=${GPU:-virtio-gpu-gl-pci}
LOG=$RUNS/$TAG.log; IMG=$RUNS/$TAG.img; MON=$RUNS/$TAG.mon; ISO=$RUNS/$TAG.iso; D=$RUNS/$TAG.iso.d
slot=""
# first come, first served: only the head of the queue looks for a free slot.
exec 8>$RUNS/.vm.queue; flock 8
while [ -z "$slot" ]; do
    for i in $(seq 0 $((${VM_SLOTS:-5} - 1))); do
        exec 9>$RUNS/.vm.lock.$i
        if flock -n 9; then slot=$i; break; fi
        exec 9>&-
    done
    [ -n "$slot" ] || sleep 0.3
done
exec 8>&-
rm -rf "$D"; mkdir -p "$D/boot/grub"
printf 'insmod all_video\ninsmod multiboot2\ninsmod vbe\ninsmod gfxterm\nset gfxmode=1280x800x32,auto\nterminal_output gfxterm\nset timeout=0\nset default=0\nmenuentry "t" {\n  set gfxpayload=keep\n  multiboot2 /boot/kurono_base.elf kurono.autologin=1 kurono.apthreads=1 %s\n  boot\n}\n' "$XARGS" > "$D/boot/grub/grub.cfg"
cp "$KERNEL" "$D/boot/kurono_base.elf"
rm -f "$ISO" "$IMG" "$MON" "$LOG"
grub-mkrescue -o "$ISO" "$D" >/dev/null 2>&1 || { echo "run: grub-mkrescue failed"; exit 1; }
rm -rf "$D"
cp --sparse=always "$DISK" "$IMG"
OFF=$(awk '$1=="KURONO-DATA"{print $2*512}' "$DISK.parts")
printf 'rm /apps/gltest.txt\nwrite %s /apps/gltest.txt\n' "$LIST" > "$RUNS/$TAG.dbg"
debugfs -w -f "$RUNS/$TAG.dbg" "$IMG?offset=$OFF" >"$RUNS/$TAG.dbgout" 2>&1
rm -f "$RUNS/$TAG.dbg"
G=(); DISP=(-display none)
if [ "$GPU" != none ]; then
    G=(-device "$GPU,id=gpu1,disable-legacy=on,iommu_platform=on${GPUARGS:-}")
    case "$GPU" in *-gl*) DISP=(-display "${GLDISP:-gtk,gl=on}") ;; esac
fi
${XNS:-} qemu-system-x86_64 -enable-kvm -cpu host -smp "$SMP" -m "$MEM" ${MACH:-} \
  -boot d -cdrom "$ISO" -drive file="$IMG",if=none,id=nv0,format=raw -device nvme,drive=nv0,serial=kurono_smoke \
  -netdev user,id=n0 -device e1000,netdev=n0 -device qemu-xhci,id=xh -device usb-kbd,bus=xh.0 -device usb-tablet,bus=xh.0 \
  -vga std -global VGA.vgamem_mb=64 "${G[@]}" "${DISP[@]}" -no-reboot -serial file:"$LOG" \
  -monitor unix:"$MON",server,nowait ${QX:-} >"$RUNS/$TAG.qemu" 2>&1 9>&- &
QP=$!
T0=$(date +%s); STOP=${STOP_RX:-"gltest. DONE"}; done_at=0
while kill -0 $QP 2>/dev/null; do
    now=$(( $(date +%s) - T0 ))
    for s in ${SHOT:-}; do
        [ "$now" -ge "$s" ] && [ ! -e "$RUNS/$TAG.$s.ppm.ok" ] && { timeout 8 python3 -I "$HERE/mon.py" "$MON" "screendump $RUNS/$TAG.$s.ppm" >/dev/null 2>&1; : > "$RUNS/$TAG.$s.ppm.ok"; }
    done
    for s in $(grep -a -o 'gltest. SHOT [A-Za-z0-9_-]*' "$LOG" 2>/dev/null | awk '{print $3}'); do      # @shot in the list
        [ -e "$RUNS/$TAG.$s.ppm.ok" ] || { timeout 8 python3 -I "$HERE/mon.py" "$MON" "screendump $RUNS/$TAG.$s.ppm" >/dev/null 2>&1; : > "$RUNS/$TAG.$s.ppm.ok"; }
    done
    if [ $done_at = 0 ] && grep -aqE "$STOP" "$LOG" 2>/dev/null; then done_at=$now; fi
    if [ $done_at != 0 ] && [ $now -ge $((done_at + ${STOP_GRACE:-3})) ]; then break; fi
    [ $now -ge "$SECS" ] && { echo "run: time limit"; break; }
    sleep 0.5
done
timeout 5 python3 -I "$HERE/mon.py" "$MON" quit >/dev/null 2>&1; sleep 1
kill $QP 2>/dev/null; sleep 1; kill -9 $QP 2>/dev/null; wait $QP 2>/dev/null
rm -f "$ISO" "$MON" "$RUNS/$TAG".*.ppm.ok "$RUNS/$TAG.dbgout"
[ -z "${KEEP:-}" ] && rm -f "$IMG"
echo "run: $TAG done after $(( $(date +%s) - T0 ))s, log $LOG"
