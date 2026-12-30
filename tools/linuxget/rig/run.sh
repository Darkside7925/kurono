#!/bin/bash
# run.sh alpine|debian: the guest builder in plain qemu, no kurono needed. makes
# the builder cpio (mkcpio.py), boots it with a blank 3072 MB image on virtio disk
# 1 and a 512 MB output disk on 2 (job.conf out=vdb), waits for KB: ok|fail,
# unpacks the outputs and checks the image. scratch: $RIG (default below).
#   env: RIG, MEM (2048), SMP (2), TIMEOUT (secs, 5400), KBARGS (extra kernel args),
#        PROBE=file (rig debugging: a shell script run in the builder root before the build, kb.debug=1)
#        QEMUX (extra qemu args, e.g. "-rtc base=2000-01-01")
#        JOB (extra job.conf keys, space separated key=val)
set -e
D=${1:?usage: run.sh alpine|debian}
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
RIG=${RIG:-$HOME/kw/imggen/tmp/setup-dl/rig}
W=$RIG/$D
MEM=${MEM:-2048}; SMP=${SMP:-2}; TIMEOUT=${TIMEOUT:-5400}
mkdir -p "$W" "$RIG/dl" "$RIG/keys" "$RIG/bin"
for t in qemu-system-x86_64 python3 openssl curl e2fsck sha256sum; do
    command -v $t >/dev/null || { echo "run.sh: missing $t" >&2; exit 1; }
done
# static helper binaries (the kernel ships them prebuilt)
REPO=$(cd "$HERE/../../.." && pwd)
[ -x "$RIG/bin/kwl-proxy" ] || musl-gcc -static -O2 -o "$RIG/bin/kwl-proxy" "$REPO/tools/debian_guest/src/kwl-proxy.c"
[ -x "$RIG/bin/kwl-audio" ] || musl-gcc -static -O2 -o "$RIG/bin/kwl-audio" "$REPO/tools/debian_guest/src/kwl-audio.c"
[ -x "$RIG/bin/kxfer" ] || musl-gcc -static -O2 -o "$RIG/bin/kxfer" "$REPO/tools/selfhost/kxfer.c"
JOBARGS=(--job distro=$D --job out=vdb)
for j in $JOB; do JOBARGS+=(--job "$j"); done
[ -n "$PROBE" ] && { JOBARGS+=(--job "probe=sh /kurono/kit/probe.sh" --extra "$PROBE=kurono/kit/probe.sh"); KBARGS="$KBARGS kb.debug=1"; }
python3 -I "$HERE/mkcpio.py" --work "$RIG" --keys "$RIG/keys" --bins "$RIG/bin" "${JOBARGS[@]}"
rm -rf "$W/out" "$W/$D.log"; mkdir -p "$W/out"
rm -f "$W/img" "$W/outdisk"
truncate -s 3072M "$W/img"
truncate -s 512M "$W/outdisk"
t0=$(date +%s)
echo "run.sh: booting the builder ($D), log $W/$D.log"
timeout $TIMEOUT qemu-system-x86_64 -enable-kvm -cpu host -m $MEM -smp $SMP \
    -kernel "$RIG/vmlinuz-virt" -initrd "$RIG/builder.cpio" \
    -append "console=ttyS0 rdinit=/init panic=5 $KBARGS" \
    -drive file="$W/img",if=virtio,format=raw,cache=unsafe \
    -drive file="$W/outdisk",if=virtio,format=raw \
    -netdev user,id=n0 -device virtio-net-pci,netdev=n0 \
    $QEMUX -display none -serial file:"$W/$D.log" -no-reboot || echo "run.sh: qemu exit $?"
t1=$(date +%s)
echo "run.sh: builder ran $((t1 - t0)) s"
grep -a '^KB: ' "$W/$D.log" | sed 's/\r$//' | tail -n 60
if ! grep -aq '^KB: ok' "$W/$D.log"; then echo "run.sh: FAILED (no KB: ok)"; exit 1; fi
tar -xf "$W/outdisk" -C "$W/out"
( cd "$W/out" && cat MANIFEST.TXT && grep -v '^[a-z]*=' MANIFEST.TXT | while read -r sum size name; do
    echo "$sum  $name" | sha256sum -c - ; done )
echo "image sectors in use:"; du -h "$W/img" | tail -n 1
echo "e2fsck: $(e2fsck -fn "$W/img" 2>&1 | tail -n 1)"
echo "downloaded: $(grep -a 'KB: info downloaded' "$W/$D.log" | tail -n 1)"
ls -l "$W/out"
# end
