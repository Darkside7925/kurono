#!/bin/bash
# end to end run of the drm userspace interface (D5): the drmcirrus container with
# kurono.kld.dri=1 and a test program (kld/tests/dri_app.c) running inside it.
#
#   regress_dri.sh <test id> [timeout s] [extra kernel cmdline]
#
# prints the [dri-app] lines and one result line:
#   REGRESS dri_<id>: PASS | FAIL <reason>
# env: LINUX, KLD_SCRATCH, KLD_SMP (4), KLD_MEM_MB (2048), DRI_OFF=1 (flag off),
#      DRI_IOMMU=1 (q35 with qemu's virtual intel-iommu, the device behind kld_iommu),
#      DRI_FAMILY=bochs (the second drm family, default drmcirrus),
#      DRI_FAMILY=virtio_gpu (the QEMU-emulatable GPU: -device virtio-gpu-pci.
#      iommu_platform=on is required, see regress_drm_virtio_gpu.sh).
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
KVER=$(cat "$ROOT/kld/KLD_KERNEL_VERSION")
SCRATCH_ROOT=${KLD_SCRATCH:-$HOME/kw/scratch/kld/dri}
TEST=${1:-1}
TIMEOUT=${2:-240}
EXTRA=${3:-}
STAMP=$(date -u +%Y%m%d_%H%M%S)_$$
SCRATCH="$SCRATCH_ROOT/run_dri${TEST}_$STAMP"
LOG="$SCRATCH/serial.log"
ISO="$SCRATCH/kurono_dri_$STAMP.iso"
GUEST_SMP=${KLD_SMP:-4}
GUEST_RAM_MB=${KLD_MEM_MB:-2048}
NEED_MEM_KB=$((GUEST_RAM_MB * 1024 + 6 * 1024 * 1024))
QP=
cleanup() {
    if [ -n "$QP" ] && kill -0 "$QP" 2>/dev/null; then kill "$QP" 2>/dev/null; sleep 1; kill -9 "$QP" 2>/dev/null; fi
    wait 2>/dev/null
    rm -f "$ISO"
}
fail() { echo "REGRESS dri_$TEST: FAIL $1"; [ -f "$LOG" ] && { echo "--- last 20 serial lines ---"; tail -20 "$LOG"; } >&2; exit 1; }
trap cleanup EXIT
[ -z "${LINUX:-}" ] && LINUX="$SCRATCH_ROOT/../linux-$KVER"
[ -d "$LINUX/include/linux" ] || fail "no linux tree"
mkdir -p "$SCRATCH"
FAM=${DRI_FAMILY:-drmcirrus}
if [ "$FAM" = bochs ]; then TAKE=1234:1111@0:4.0; QDEV="-device bochs-display,id=bochs0,addr=0x4"; ELF=kld_bochs.elf; CE=kld-bochs.elf
elif [ "$FAM" = virtio_gpu ]; then TAKE=1af4:1050; QDEV="-device virtio-gpu-pci,id=vgpu0,addr=0x4,disable-legacy=on,iommu_platform=on"; ELF=kld_virtio_gpu.elf; CE=kld-virtio_gpu.elf
else TAKE=1013:00b8; QDEV="-device cirrus-vga,id=cirrus0,addr=0x4"; ELF=kld_drmcirrus.elf; CE=kld-drmcirrus.elf; fi
make -C "$ROOT/kld" driver=$FAM LINUX="$LINUX" -j"$(nproc)" >"$SCRATCH/build.log" 2>&1 || fail "container build ($SCRATCH/build.log)"
cp "$ROOT/kld/build/$FAM/$CE" "$ROOT/src/userprogs/$ELF" || fail "copy container"
if [ "${DRI_OFF:-0}" = 1 ]; then CMD="kurono.kld=auto kurono.kld.take=$TAKE $EXTRA"
else CMD="kurono.kld=auto kurono.kld.take=$TAKE kurono.kld.dri=1 kurono.kld.dri.test=$TEST $EXTRA"; fi
# KURONO_ISO_FILE_KERNELS=0: the default file-kernel ISO is EFI-only and this
# rig boots SeaBIOS (-machine pc, no OVMF), so it could not read the ISO at all
# ("could not read from CDROM"). Same one-line fix the other KLD rigs carry.
#
[ "${DRI_IOMMU:-0}" = 1 ] || CMD="$CMD kurono.kld.iommu=0"   # no iommu in that machine
make -C "$ROOT/src" iso -j"$(nproc)" KURONO_KERNEL_BASE=0x14000000 KURONO_KLD_EMBED=1 \
    KURONO_ISO_FILE_KERNELS=0 \
    KURONO_EXTRA_CMDLINE="$CMD" >"$SCRATCH/iso.log" 2>&1 || fail "iso build ($SCRATCH/iso.log)"
cp "$ROOT/build/kurono.iso" "$ISO" || fail "copy iso"
waited=0
while :; do
    avail=$(awk '/^MemAvailable:/ { print $2 }' /proc/meminfo)
    [ -n "$avail" ] && [ "$avail" -ge "$NEED_MEM_KB" ] && break
    waited=$((waited + 10)); [ "$waited" -ge 1200 ] && fail "memory"
    sleep 10
done
echo "[regress] cmdline: $CMD ; serial log $LOG" >&2
MACH="-machine pc"; [ "${DRI_IOMMU:-0}" = 1 ] && MACH="-machine q35,kernel-irqchip=split -device intel-iommu,caching-mode=on"
qemu-system-x86_64 -enable-kvm -cpu host -smp "$GUEST_SMP" -m "${GUEST_RAM_MB}M" $MACH -nodefaults \
    -device VGA,addr=0x3 $QDEV -boot d -cdrom "$ISO" -display none \
    -no-reboot -serial file:"$LOG" -monitor unix:"$SCRATCH/mon.sock",server,nowait >"$SCRATCH/qemu.err" 2>&1 &
QP=$!
deadline=$((SECONDS + TIMEOUT))
res=
while [ "$SECONDS" -lt "$deadline" ]; do
    if [ -f "$LOG" ]; then
        if [ "${DRI_OFF:-0}" = 1 ]; then grep -aq '\[kdrm\] moving block frames=120' "$LOG" && { res=ok; break; }
        else
            if [ "$TEST" = 18 ]; then
                grep -aq 'rdblock [0-9]* returned' "$LOG" && grep -aq 'pollblock [0-9]* returned' "$LOG" && { res=ok; break; }
            elif [ "$TEST" = 16 ]; then
                grep -aq 'dmasrv [0-9]* done' "$LOG" && { res=ok; break; }
            elif [ "$TEST" = 6 ]; then
                [ "$(grep -ac 'child [0-9]* done ok=' "$LOG")" -ge 3 ] && { res=ok; break; }
            elif [ "$TEST" = 19 ]; then
                # test 19 runs test 1 first, whose "t1 PASS" line would match a
                # bare t[0-9] pattern and cut the run off before t19 finished.
                grep -aq "\[dri-app\] t19 \(PASS\|FAIL\)" "$LOG" && { res=ok; break; }
            else
                grep -aq "\[dri-app\] t[0-9a-z]*\( loop\)\? \(PASS\|FAIL\)\|\[dri-app\] all " "$LOG" && { res=ok; break; }
            fi
        fi
    fi
    kill -0 "$QP" 2>/dev/null || break
    sleep 2
done
sleep 2
grep -a '\[dri-app\]\|\[kld-dri\]\|\[kdrm-uapi\]\|\[dri\]\|kld-stub\|kld-warn\|PANIC\|panic' "$LOG" | head -${DRI_LINES:-80}
[ -n "$res" ] || fail "no result line within ${TIMEOUT}s"
grep -aq '\[kld-stub\]' "$LOG" && fail "[kld-stub] hit"
if [ "${DRI_OFF:-0}" = 1 ]; then grep -aq '\[dri\]\|\[kld-dri\]' "$LOG" && fail "dri lines with the flag off"; echo "REGRESS dri_off: PASS"; exit 0; fi
grep -aq 'CHECK FAILED' "$LOG" && fail "a check failed"
grep -aq '\[kld-warn\] broker tlb-proven free queue full' "$LOG" && fail "the broker proof queue overflowed (frames leaked)"
if [ "$TEST" = 18 ]; then
    det=$(grep -a 'container detached' "$LOG" | head -1 | sed 's/^\[\([0-9]*\)\].*/\1/')
    rd=$(grep -a 'rdblock [0-9]* returned' "$LOG" | head -1 | sed 's/^\[\([0-9]*\)\].*/\1/')
    po=$(grep -a 'pollblock [0-9]* returned' "$LOG" | head -1 | sed 's/^\[\([0-9]*\)\].*/\1/')
    echo "[regress] container detached at $det ms, reader returned at $rd ms, poller at $po ms" >&2
    [ -n "$det" ] && [ -n "$rd" ] && [ -n "$po" ] || fail "reader or poller never returned"
    [ $((rd - det)) -le 2000 ] && [ $((po - det)) -le 2000 ] || fail "reader/poller returned later than 2 s after the container died"
    grep -a 'rdblock [0-9]* returned' "$LOG" | grep -Eq 'returned -1 errno (19|5)' || fail "reader did not get ENODEV/EIO"
    grep -a 'pollblock [0-9]* returned' "$LOG" | grep -Eq 'revents 0x(18|19|1c|1d)' || fail "poller did not see POLLHUP|POLLERR"
fi
if [ "$TEST" = 16 ]; then
    grep -a 'dmasrv [0-9]* done' "$LOG" | grep -Eq 'ok=[1-9][0-9]* bad=0([^0-9]|$)' || fail "the receiver of the dma-buf did not read intact pixels to the end"
    grep -aq 'container detached' "$LOG" || fail "the container never detached (it was not really killed)"
fi
if [ "$TEST" = 6 ]; then
    grep -a 'child [0-9]* done' "$LOG" | grep -qv 'bad=0' && fail "a surviving process read corrupted data"
    grep -aq 'container detached' "$LOG" || fail "the container never detached (it was not really killed)"
    [ "$(grep -a 'child [0-9]* done' "$LOG" | grep -c 'ioctl=19')" -ge 3 ] || fail "an ioctl on a file of the dead container did not answer ENODEV"
fi
grep -a "\[dri-app\] t[0-9a-z]* FAIL" "$LOG" && fail "test reported FAIL"
if [ "$TEST" = 4 ]; then
    mx=$(grep -a '\[kld-dri\] kld-dri:' "$LOG" | sed 's/.*objs=\([0-9]*\).*/\1/' | sort -n | tail -1)
    mn=$(grep -a '\[kld-dri\] kld-dri:' "$LOG" | sed 's/.*objs=\([0-9]*\).*/\1/' | sort -n | head -1)
    echo "[regress] kernel object count over the loop: min $mn max $mx" >&2
    [ $((mx - mn)) -le 1 ] || fail "kernel object count grew ($mn -> $mx)"
fi
echo "REGRESS dri_$TEST: PASS (log $LOG)"
