#!/bin/bash
# build_wifi_fw.sh - pack the setup ISO's Wi-Fi firmware container. usage: build_wifi_fw.sh <firmware
# dir> <out.bin> [limit MB] Compiles tools/linuxget/mkfwimg.cpp against the kernel's own lz4 codec
# (src/kernel/kmemx_lz4.cpp), so the kernel decodes with the identical code.
set -eu

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
DIR=${1:?usage: build_wifi_fw.sh <firmware dir> <out.bin> [limit MB]}
OUT=${2:?usage: build_wifi_fw.sh <firmware dir> <out.bin> [limit MB]}
LIMIT=${3:-0}
PROFILE=${4:-setup}

[ -d "$DIR" ] || { echo "build_wifi_fw: no firmware dir $DIR (run: python3 -I tools/linuxget/wifi_fw.py fetch $DIR)" >&2; exit 2; }
mkdir -p "$(dirname "$OUT")"

# the pinned set is the truth: verify before packing
python3 -I "$ROOT/tools/linuxget/wifi_fw.py" verify "$DIR" --profile "$PROFILE" >&2 || {
    echo "build_wifi_fw: $DIR does not match the pinned table" >&2; exit 1; }

CC=${HOSTCXX:-g++}
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
# host build of the packer, same codec source as the kernel
$CC -std=c++17 -O2 -fno-exceptions -fno-rtti -mcmodel=large -I "$ROOT/src" \
    "$ROOT/tools/linuxget/mkfwimg.cpp" "$ROOT/src/kernel/kmemx_lz4.cpp" \
    -o "$TMP/mkfwimg" || { echo "build_wifi_fw: mkfwimg build failed" >&2; exit 1; }

"$TMP/mkfwimg" "$DIR" "$OUT" --limit "$LIMIT"
ls -l "$OUT"
# end
