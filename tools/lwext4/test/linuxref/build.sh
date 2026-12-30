#!/bin/bash
# build.sh [KERNEL]   KERNEL = alpine (default) | 612
#
# Builds e4lbench.c (static musl) and the initramfs cpio.gz around it:
# busybox (static, /usr/bin/busybox), /init (init.sh), and, for the Alpine virt
# kernel, the module tree from that kernel's own initramfs (ext4 and nvme are
# modules there). No downloads: everything comes from the box.
#
# Output: $OUT (default $HOME/kw/runs/linuxref-initrd.cpio.gz)
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
KERNEL=${1:-alpine}
OUT=${OUT:-$HOME/kw/runs/linuxref-initrd-$KERNEL.cpio.gz}
SP=${SP:-$HOME/kw/runs/linuxref-build}
ALKR=$HOME/kw/wt/ext4-lead/Alpine/initramfs-virt
mkdir -p "$SP" "$(dirname "$OUT")"

CC="musl-gcc -O2 -static -Wall -Wextra -idirafter /usr/include -idirafter /usr/include/x86_64-linux-gnu"
$CC -o "$SP/bench" "$HERE/e4lbench.c" || { echo "build: e4lbench.c failed"; exit 1; }

D=$SP/root-$KERNEL
rm -rf "$D"; mkdir -p "$D/bin" "$D/proc" "$D/sys" "$D/dev" "$D/mnt" "$D/tmp"
cp /usr/bin/busybox "$D/busybox"
cp "$SP/bench" "$D/bench"
cp "$HERE/init.sh" "$D/init"
chmod +x "$D/init"
# the LKL-leg comparison workload (e4.lkl=1 in /init) and its timer
musl-gcc -O2 -static -o "$D/nsdate" "$HERE/nsdate.c" || { echo "build: nsdate failed"; exit 1; }
musl-gcc -O2 -static -o "$D/e4lrw" "$HERE/e4lrw.c" || { echo "build: e4lrw failed"; exit 1; }
cp "$HERE/lklbench.sh" "$D/lklbench.sh"
chmod +x "$D/lklbench.sh"

if [ "$KERNEL" = alpine ]; then
    [ -f "$ALKR" ] || { echo "build: $ALKR missing"; exit 1; }
    MOD=$SP/alpine-modules
    if [ ! -d "$MOD" ]; then
        mkdir -p "$MOD"
        ( cd "$MOD" && gzip -dc "$ALKR" | cpio -id --quiet 'usr/lib/modules/*' 2>/dev/null || true )
        find "$MOD" -name '*.ko.gz' -print0 | while IFS= read -r -d '' f; do gunzip -f "$f"; done
    fi
    mkdir -p "$D/lib"
    cp -a "$MOD/usr/lib/modules" "$D/lib/modules"
    echo "build: modules $(find "$D/lib/modules" -name '*.ko' | wc -l) from the Alpine initramfs"
elif [ "$KERNEL" != 612 ]; then
    echo "build: unknown kernel '$KERNEL' (alpine|612)"; exit 1
fi

( cd "$D" && find . | cpio -o -H newc --quiet 2>/dev/null | gzip -1 ) > "$OUT"
echo "build: $OUT $(stat -c %s "$OUT") bytes"
