#!/bin/bash
# cutfuzz.sh [SEEDS=4] - power cuts on the host against the real driver, its real journal replay
# and e2fsck (see cutfuzz.cpp). env: FIRST=1 TEAR=0 CASES=400 OPS=400 JOBS=8 MB=64 BIN=path (build only
# once) MKFS="-b 1024 ..." (a volume made by mke2fs instead of kurono's mkfs).
set -u
HERE=$(cd "$(dirname "$0")" && pwd); S=$(cd "$HERE/../../src" && pwd)
N=${1:-4}; T=$(mktemp -d /dev/shm/cutfuzz.XXXXXX); trap 'rm -rf "$T"' EXIT
BIN=${BIN:-$T/cutfuzz}
if [ ! -x "$BIN" ]; then
    CF="-std=c++17 -ffreestanding -O2 -fno-exceptions -fno-rtti -mno-red-zone -fno-stack-protector -I $S"
    LW="-DCONFIG_USE_DEFAULT_CFG=1 -DCONFIG_USE_USER_MALLOC=1 -DCONFIG_HAVE_OWN_ERRNO=1 -DCONFIG_HAVE_OWN_ASSERT=1
        -DCONFIG_DEBUG_PRINTF=0 -DCONFIG_DEBUG_ASSERT=0 -DCONFIG_BLOCK_DEV_CACHE_SIZE=16
        -I$S/third_party/lwext4_port/include -I$S/third_party/lwext4/include"
    {   g++ $CF -c "$S/linux/ext4.cpp" -o "$T/ext4.o" &
        g++ $CF -c "$S/fs/ext4_mkfs.cpp" -o "$T/mkfs.o" &
        g++ $CF -DE4HOST_REAL_REPLAY -c "$HERE/stubs.cpp" -o "$T/stubs.o" &
        g++ $CF $LW -c "$S/third_party/lwext4_port/lwext4_port.cpp" -o "$T/port.o" &
        g++ -std=c++17 -O2 -fno-exceptions -fpermissive -w -I "$S" -c "$HERE/cutfuzz.cpp" -o "$T/cutfuzz.o" &
        for c in "$S"/third_party/lwext4/src/*.c; do
            gcc -std=c99 -ffreestanding -O2 -mno-red-zone $LW -include "$S/third_party/lwext4_port/include/lwext4_user.h" \
                -c "$c" -o "$T/lw_$(basename "$c" .c).o" &
        done; wait; } 2> "$T/err"
    g++ "$T"/*.o -o "$BIN" 2>> "$T/err" || { cat "$T/err"; echo "CUTFUZZ: FAIL build"; exit 1; }
fi
rc=0
for s in $(seq "${FIRST:-1}" $((${FIRST:-1} + N - 1))); do
    if [ -n "${MKFS:-}" ]; then
        truncate -s "${MB:-64}M" "$T/i.img"; mkfs.ext4 -q -F $MKFS "$T/i.img" || exit 1
        export IMG=$T/i.img
    fi
    "$BIN" "$s" 2>&1 || rc=1
done
exit $rc
