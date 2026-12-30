#!/bin/bash
set -u

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
KVER=$(cat "$ROOT/kld/KLD_KERNEL_VERSION")
SCRATCH_ROOT=${KLD_SCRATCH:-/root/kldscratch}
STAMP=$(date -u +%Y%m%d_%H%M%S)_$$
SCRATCH="$SCRATCH_ROOT/regress_wl_dmabuf_$STAMP"
LOG="$SCRATCH/serial.log"
ISO="$SCRATCH/kurono_wldma_$STAMP.iso"
SHOT="$SCRATCH/shot.ppm"
MON="$SCRATCH/mon.sock"
TIMEOUT=${KLD_REG_TIMEOUT:-300}
GUEST_SMP=${KLD_SMP:-4}
GUEST_RAM_MB=${KLD_MEM_MB:-2048}
NEED_MEM_KB=$((GUEST_RAM_MB * 1024 + 4 * 1024 * 1024))
FAM=${DRI_FAMILY:-virtio_gpu}
if [ "$FAM" = bochs ]; then TAKE=1234:1111@0:4.0; QDEV="-device bochs-display,id=bochs0,addr=0x4"; ELF=kld_bochs.elf; CE=kld-bochs.elf; DSHOT=bochs0
elif [ "$FAM" = virtio_gpu ]; then TAKE=1af4:1050; QDEV="-device virtio-gpu-pci,id=vgpu0,addr=0x4,disable-legacy=on,iommu_platform=on"; ELF=kld_virtio_gpu.elf; CE=kld-virtio_gpu.elf; DSHOT=vga0
else TAKE=1013:00b8; QDEV="-device cirrus-vga,id=cirrus0,addr=0x4"; ELF=kld_drmcirrus.elf; CE=kld-drmcirrus.elf; DSHOT=cirrus0; fi
QP=

cleanup() {
    if [ -n "$QP" ] && kill -0 "$QP" 2>/dev/null; then
        kill "$QP" 2>/dev/null
        sleep 1
        kill -9 "$QP" 2>/dev/null
    fi
    wait 2>/dev/null
    rm -f "$ISO"
}
fail() {
    echo "REGRESS wl_dmabuf: FAIL $1"
    if [ -f "$LOG" ]; then
        { echo "--- serial.log (last 30 lines) ---"; tail -30 "$LOG"; } >&2
    fi
    exit 1
}
trap cleanup EXIT

if [ -z "${LINUX:-}" ]; then
    for c in "$ROOT/../third_party/linux-$KVER" \
             "$SCRATCH_ROOT/linux-$KVER" \
             "$HOME/kw/linuxsrc/linux-$KVER"; do
        if [ -d "$c/include/linux" ]; then LINUX="$c"; break; fi
    done
fi
[ -n "${LINUX:-}" ] && [ -d "$LINUX/include/linux" ] || fail "no configured linux-$KVER tree (set LINUX=)"
command -v qemu-system-x86_64 >/dev/null || fail "qemu-system-x86_64 not found"
command -v musl-gcc >/dev/null || fail "musl-gcc not found"
[ -e /dev/kvm ] || fail "/dev/kvm not available"

mkdir -p "$SCRATCH"
echo "[regress] building the $FAM container (test 20)" >&2
make -C "$ROOT/kld" driver="$FAM" LINUX="$LINUX" -j"$(nproc)" \
    >"$SCRATCH/build.log" 2>&1 || fail "container build (see $SCRATCH/build.log)"
cp "$ROOT/kld/build/$FAM/$CE" "$ROOT/src/userprogs/$ELF" \
    || fail "copy container"

echo "[regress] building the ISO" >&2
# Two VGA-class adapters (the native stdvga plus the family's cirrus/bochs) make the native BGA
# scanout unreadable, so for those families the desktop is mirrored onto the KLD card
# (kurono.kld.display=mirror, the display hook) and the pixel compare reads that device.
# virtio-gpu is not VGA-class: the desktop stays on vga0.
DISPMODE=
[ "$FAM" != virtio_gpu ] && DISPMODE="kurono.kld.display=mirror"
make -C "$ROOT/src" iso -j"$(nproc)" KURONO_KERNEL_BASE=0x14000000 \
    KURONO_KLD_EMBED=1 KURONO_ISO_FILE_KERNELS=0 \
    KURONO_EXTRA_CMDLINE="kurono.kld.iommu=0 kurono.kld=auto kurono.kld.take=$TAKE kurono.kld.dri=1 kurono.kld.dri.test=20 $DISPMODE" \
    >"$SCRATCH/iso.log" 2>&1 || fail "iso build (see $SCRATCH/iso.log)"
[ -f "$ROOT/build/kurono.iso" ] || fail "iso missing after build"
cp "$ROOT/build/kurono.iso" "$ISO" || fail "copy iso"

waited=0
while :; do
    avail=$(awk '/^MemAvailable:/ { print $2 }' /proc/meminfo)
    [ -n "$avail" ] && [ "$avail" -ge "$NEED_MEM_KB" ] && break
    waited=$((waited + 10))
    if [ "$waited" -ge 1200 ]; then
        fail "MemAvailable ${avail:-?} kB below $NEED_MEM_KB kB after 20 min"
    fi
    echo "[regress] waiting for memory: ${avail:-?} kB / $NEED_MEM_KB kB" >&2
    sleep 10
done

echo "[regress] booting qemu (-smp $GUEST_SMP -m ${GUEST_RAM_MB}M, family $FAM), log $LOG" >&2
# the native desktop draws on the VGA; the container's family is its own device.
qemu-system-x86_64 -enable-kvm -cpu host -smp "$GUEST_SMP" -m "${GUEST_RAM_MB}M" \
    -machine pc -nodefaults -device VGA,id=vga0,addr=0x3 $QDEV \
    -boot d -cdrom "$ISO" -display none -no-reboot -serial file:"$LOG" \
    -monitor unix:"$MON",server,nowait >"$SCRATCH/qemu.err" 2>&1 &
QP=$!

ok=0
deadline=$((SECONDS + TIMEOUT))
while [ "$SECONDS" -lt "$deadline" ]; do
    if [ -f "$LOG" ] && grep -aq '\[dri-app\] t20 committed' "$LOG"; then ok=1; break; fi
    kill -0 "$QP" 2>/dev/null || break
    sleep 1
done
[ "$ok" = 1 ] || fail "no [dri-app] t20 committed in serial log"

sleep 1
python3 - "$MON" "$SHOT" "$DSHOT" <<'PY' >"$SCRATCH/screendump.log" 2>&1
import socket, sys, time
sock, shot, dev = sys.argv[1], sys.argv[2], sys.argv[3]
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect(sock)
s.settimeout(2)
try:
    s.recv(65536)
except Exception:
    pass
s.sendall(("screendump %s %s\n" % (shot, dev)).encode())
time.sleep(1.2)
try:
    while True:
        s.recv(65536)
except Exception:
    pass
s.close()
PY
[ -s "$SHOT" ] || fail "screendump missing (see $SCRATCH/screendump.log)"

python3 "$ROOT/kld/tests/find_wl_bars.py" "$SHOT" >"$SCRATCH/compare.log" 2>&1 \
    || fail "pattern compare failed ($(cat "$SCRATCH/compare.log"))"

grep -aq '\[kld-stub\]' "$LOG" && fail "[kld-stub] hit"
grep -aq 'LX_UNIMPL' "$LOG" && fail "LX_UNIMPL hit"
grep -aq '\[kld-warn\]' "$LOG" && fail "[kld-warn] hit"

echo "[regress] compare: $(cat "$SCRATCH/compare.log")" >&2
echo "[regress] serial log kept at $LOG" >&2
echo "REGRESS wl_dmabuf: PASS"
exit 0

# end
