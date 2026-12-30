#!/bin/bash
# read-only iGPU run. Do not run the hardware mode until someone has given a written go-ahead.
#
# Usage:
#   run_d44_readonly.sh --model <edp|tc|none>   test the procedure on the model
#   run_d44_readonly.sh --hw                     the hardware run
# Prints "D44: PASS <log>" or "D44: ABORT <reason>" / "D44: FAIL <reason>".
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
MODE=${1:-}
VARIANT=${2:-edp}
SCR=${KLD_SCRATCH:-$HOME/kw/scratch/kld/gfx}/d44_$(date -u +%H%M%S)
LOG=$SCR/serial.log
TIMEOUT=${D44_TIMEOUT:-150}
DEV=0000:00:02.0
GUEST_BDF=0:5.0
QP=
mkdir -p "$SCR"

abort() { echo "D44: ABORT $1"; exit 2; }
fail()  { echo "D44: FAIL $1 (log $LOG)"; exit 1; }

case "$MODE" in
    --model) ;;
    --hw) ;;
    *) abort "usage: --model <variant> | --hw" ;;
esac

# kernel arguments: the payload, the read-only policy and every native-stage
# switch the run document section A requires.
REQ="kurono.kld=auto kurono.kld.bar=ro kurono.wp=1 kurono.kld.d44dump=1 kurono.igpu.aux=0 kurono.igpu.modeset=0 kurono.ptaudit=1"
if [ "$MODE" = --model ]; then
    CMD="$REQ kurono.kld.take=8086:7d67@fe:0.0 kurono.kld.model=i915:$VARIANT"
else
    CMD="$REQ kurono.kld.take=8086:7d67@$GUEST_BDF"
fi
for t in kurono.kld=auto kurono.kld.bar=ro kurono.wp=1 kurono.kld.d44dump=1 kurono.igpu.aux=0 kurono.igpu.modeset=0; do
    case " $CMD " in *" $t "*) ;; *) abort "command line lacks $t" ;; esac
done
for t in $CMD; do
    case "$t" in
        kurono.igpu.*=0) ;;
        kurono.igpu.*|kurono.kld.display=*) abort "command line has $t (a native igpu stage or the display bridge)" ;;
    esac
done
case " $CMD " in *" kurono.kld.take=8086:7d67@"*) ;; *) abort "command line lacks the take with a bdf (the native guard keys on it)" ;; esac
echo "$CMD" > "$SCR/cmdline.txt"

# pre-flight (hardware mode): the device is on vfio-pci, nobody holds it, and
# the host log is clean.
NEED_KB=$(( (4 + 6) * 1024 * 1024 ))
avail=$(awk '/^MemAvailable:/ {print $2}' /proc/meminfo)
[ "$avail" -ge "$NEED_KB" ] || abort "MemAvailable $avail kB < $NEED_KB kB"
if [ "$MODE" = --hw ]; then
    [ "$(basename "$(readlink /sys/bus/pci/devices/$DEV/driver)")" = vfio-pci ] || abort "$DEV is not on vfio-pci"
    grp=$(basename "$(readlink /sys/bus/pci/devices/$DEV/iommu_group)")
    if sudo -n fuser /dev/vfio/$grp >/dev/null 2>&1; then abort "/dev/vfio/$grp is held by another process"; fi
    ps -eo comm | grep -q '^qemu-system' && abort "another qemu is running"
    sudo -n dmesg > "$SCR/dmesg_before.txt" 2>/dev/null || abort "cannot read host dmesg"
    grep -iE "dmar.*fault|vfio.*(err|fail)" "$SCR/dmesg_before.txt" | tail -5 > "$SCR/dmesg_before_errors.txt"
    [ -s "$SCR/dmesg_before_errors.txt" ] && abort "host dmesg already has dmar/vfio errors"
    cat /sys/bus/pci/devices/$DEV/vendor /sys/bus/pci/devices/$DEV/device > "$SCR/ids_before.txt"
fi

# build: the i915 container (stripped) and the iso with the arguments above.
#
strip --strip-debug -o "$ROOT/src/userprogs/kld_i915.elf" "$ROOT/kld/build/i915/kld-i915.elf" || abort "no built i915 container"
# KURONO_ISO_FILE_KERNELS=0: model mode boots with SeaBIOS (-machine pc) and the
# merged default (=1) ISO is EFI-only, so SeaBIOS cannot read it. HARDWARE mode
# boots the iso with QEMU's default firmware too. =0 builds the El Torito BIOS
# image that both can start.
make -C "$ROOT/src" iso -j"$(nproc)" KURONO_KERNEL_BASE=0x14000000 KURONO_KLD_EMBED=1 \
    KURONO_ISO_FILE_KERNELS=0 \
    KURONO_EXTRA_CMDLINE="$CMD" > "$SCR/iso.log" 2>&1 || abort "iso build failed"
cp "$ROOT/build/kurono.iso" "$SCR/d44.iso" || abort "iso copy"

cleanup() {
    if [ -n "$QP" ] && kill -0 "$QP" 2>/dev/null; then
        kill "$QP" 2>/dev/null; sleep 2; kill -9 "$QP" 2>/dev/null
    fi
    rm -f "$SCR/d44.iso"
}
trap cleanup EXIT

if [ "$MODE" = --model ]; then
    qemu-system-x86_64 -enable-kvm -cpu host -smp 4 -m 4096M -machine pc -nodefaults \
        -device VGA,addr=0x3 -boot d -cdrom "$SCR/d44.iso" -display none -no-reboot \
        -serial file:"$LOG" > "$SCR/qemu.err" 2>&1 &
else
    sudo -n qemu-system-x86_64 -enable-kvm -cpu host -smp 4 -m 4G \
        -machine q35,kernel-irqchip=split \
        -device intel-iommu,caching-mode=on,intremap=on,aw-bits=39 \
        -nodefaults -nic none -boot d -cdrom "$SCR/d44.iso" \
        -device VGA,addr=0x3 \
        -device vfio-pci,host=$DEV,addr=0x5,x-igd-opregion=on,rombar=0 \
        -display none -no-reboot -serial file:"$LOG" > "$SCR/qemu.err" 2>&1 &
fi
QP=$!   # our own qemu (or the sudo that runs it, which relays signals)

result=timeout
t_end=$((SECONDS + TIMEOUT))
while [ "$SECONDS" -lt "$t_end" ]; do
    kill -0 "$QP" 2>/dev/null || { result=qemu-exited; break; }
    if [ -f "$LOG" ]; then
        grep -aq "\[d44\] dump done" "$LOG" && { result=done; sleep 3; break; }
        grep -aq "write to broker mapping refused\|LX_UNIMPL\|RAWEXC\]\|PANIC" "$LOG" && { result=fault; break; }
    fi
    sleep 1
done
kill "$QP" 2>/dev/null; sleep 2; kill -9 "$QP" 2>/dev/null; QP=

# post-flight (hardware mode): new dmar/vfio lines in the host log, the device
# still on vfio-pci and answering config reads with the same ids.
if [ "$MODE" = --hw ]; then
    sudo -n dmesg > "$SCR/dmesg_after.txt" 2>/dev/null
    diff "$SCR/dmesg_before.txt" "$SCR/dmesg_after.txt" | grep '^>' | grep -iE "dmar|vfio|iommu|0000:00:02.0" > "$SCR/dmesg_new.txt"
    [ "$(basename "$(readlink /sys/bus/pci/devices/$DEV/driver)")" = vfio-pci ] || fail "$DEV left vfio-pci"
    cat /sys/bus/pci/devices/$DEV/vendor /sys/bus/pci/devices/$DEV/device > "$SCR/ids_after.txt"
    cmp -s "$SCR/ids_before.txt" "$SCR/ids_after.txt" || fail "device ids changed after the run"
    grep -iqE "fault|error|fail" "$SCR/dmesg_new.txt" && fail "new host dmesg errors (see $SCR/dmesg_new.txt)"
fi

# what the guest saw: native igpu log lines (should be the read-only probe
# only) and the dump.
grep -a -c "\[igpu-aux\]\|\[igpu-modeset\]" "$LOG" > "$SCR/native_write_stages.txt" 2>/dev/null
grep -a "\[d44\]" "$LOG" | tr -d '\r' > "$SCR/dump.txt"
nw=$(grep -a "\[igpu-aux\] skipped\|\[igpu-aux\]" "$LOG" | grep -av skipped | wc -l)
[ "$result" = done ] || fail "run ended by: $result"
grep -aq "i915 container exited rc=0" "$LOG" || fail "the dump container did not exit with rc 0"
[ "$nw" -eq 0 ] || fail "a native aux stage ran ($nw lines)"
grep -aq "\[igpu-modeset\]" "$LOG" && ! grep -aq "\[igpu-modeset\] skipped" "$LOG" && fail "a native modeset line"
if [ "$MODE" = --hw ]; then
    # main's guard (a99a00e): the native stack must report the device taken.
    grep -aq "\[igpu\] taken by kld" "$LOG" || fail "no '[igpu] taken by kld' line: the native guard did not engage"
    grep -aq "\[GPU\] Intel: taken by kld, skipped" "$LOG" || fail "no '[GPU] Intel: taken by kld, skipped' line"
fi
echo "D44: PASS mode=$MODE variant=$VARIANT dump=$SCR/dump.txt ($(wc -l < "$SCR/dump.txt") lines) log=$LOG"
exit 0
# end
