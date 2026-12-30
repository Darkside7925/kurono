#!/bin/bash
# build a private qemu with the gb205 model in it. nothing is installed.
#   build_qemu.sh <qemu source tree, configured in build/>
# needs build/nouveau/gb205_abi.h (make driver=nouveau model-abi).
set -eu
Q=${1:-$HOME/kw/qemu-src/qemu-10.0.13}
HERE=$(cd "$(dirname "$0")" && pwd)
cp "$HERE/gb205.c" "$HERE/../../build/nouveau/gb205_abi.h" "$Q/hw/misc/"
grep -q "gb205.c" "$Q/hw/misc/meson.build" || echo "system_ss.add(files('gb205.c'))" >> "$Q/hw/misc/meson.build"
ninja -C "$Q/build" -j4 qemu-system-x86_64 | tail -3
"$Q/build/qemu-system-x86_64" -device help 2>/dev/null | grep gb205
