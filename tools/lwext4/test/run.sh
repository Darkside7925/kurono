#!/bin/bash
# host test for the vendored lwext4: filesystem operations, then a real
# crash-dirty journal and its replay, with e2fsck -fn after every phase.
#
#   tools/lwext4/test/run.sh [IMAGE]
#
# Needs mkfs.ext4/e2fsck (e2fsprogs). Never touches a real disk: everything is
# an image file in $TMPDIR (default /tmp).
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
SRC=$ROOT/src/third_party/lwext4
IMG=${1:-${TMPDIR:-/tmp}/lwtest.img}
BIN=${TMPDIR:-/tmp}/lwtest.bin

fail() { echo "LWTEST: FAIL $*"; exit 1; }

command -v mkfs.ext4 >/dev/null || fail "mkfs.ext4 missing"
command -v e2fsck >/dev/null || fail "e2fsck missing"

echo "== build"
gcc -O2 -g -std=gnu11 -I"$SRC/include" -DCONFIG_USE_DEFAULT_CFG=1 \
    "$HERE/lwtest.c" "$SRC"/src/*.c -o "$BIN" || fail "compile"
echo "build: PASS"

echo "== mkfs.ext4 $IMG"
rm -f "$IMG"
truncate -s 320M "$IMG" || fail "truncate"
# Default mke2fs 1.47 features, on purpose: that is what a Debian 13 image actually carries
# (metadata_csum, metadata_csum_seed, orphan_file, 64bit). orphan_file is a COMPAT feature (0x1000 in
# s_feature_compat, bit 12), not incompatible: it needs no support to mount, and lwext4 accepts it and
# mounts it. Testing the default image is the only way to catch a regression in what real disks carry.
mkfs.ext4 -q -F "$IMG" || fail "mkfs"
e2fsck -fn "$IMG" >/dev/null 2>&1 || fail "e2fsck after mkfs"
echo "mkfs: PASS"

echo "== fill (write/read/rename/unlink/large/many dirs)"
"$BIN" fill "$IMG" || fail "fill"
e2fsck -fn "$IMG" || fail "e2fsck is not clean after fill"
echo "fill+e2fsck: PASS"

echo "== crash (journal running, process dies without unmount)"
"$BIN" crash "$IMG" || fail "crash phase"
# e2fsck -fn skips journal recovery, so ask the superblock instead.
if dumpe2fs -h "$IMG" 2>/dev/null | grep -q needs_recovery; then
    echo "journal is dirty after the crash, as intended"
    DIRTY=1
else
    fail "no needs_recovery flag after the crash (journal was never dirty)"
fi

echo "== recover (mount rw + ext4_recover + umount)"
"$BIN" recover "$IMG" || fail "recover"
e2fsck -fn "$IMG" || fail "e2fsck is not clean after journal replay"
echo "recover+e2fsck: PASS"

echo "== verify (crash-phase files survived replay)"
"$BIN" verify "$IMG" || fail "verify"
e2fsck -fn "$IMG" >/dev/null || fail "e2fsck after verify"
echo "verify: PASS"

echo "LWTEST: ALL PASS (dirty_before_recover=$DIRTY)"
