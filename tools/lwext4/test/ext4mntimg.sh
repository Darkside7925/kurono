#!/bin/bash
# ext4mntimg.sh OUT.img [SIZE_MB] - build a GPT disk with one ext4 partition
# named KURONO-LINUX holding /hello.txt, for `kurono.ext4mounttest=1`.
#
# The name matters: ForeignParts lists every partition except Kurono's own
# (KURONO, KURONO-LINUX, KRECOVERY), so a partition called KURONO-LINUX is
# writable by the driver, which is exactly the "Linux partition Kurono owns"
# case the mount test needs. The image is attached as a qemu AHCI disk.
set -u
OUT=${1:?usage: ext4mntimg.sh OUT.img [SIZE_MB]}
MB=${2:-256}
T=${TMPDIR:-/tmp}/ext4mnt.$$
mkdir -p "$T" || exit 1
trap 'rm -rf "$T"' EXIT

command -v mkfs.ext4 >/dev/null || { echo "ext4mntimg: mkfs.ext4 missing" >&2; exit 1; }
command -v debugfs   >/dev/null || { echo "ext4mntimg: debugfs missing" >&2; exit 1; }
command -v sgdisk    >/dev/null || { echo "ext4mntimg: sgdisk missing" >&2; exit 1; }

PART=$T/part.img
truncate -s $((MB - 8))M "$PART" || exit 1
mkfs.ext4 -q -F -L KURONO_EXT4 "$PART" || { echo "ext4mntimg: mkfs failed" >&2; exit 1; }
printf 'hello from the ext4 partition, mounted by the shell test\n' > "$T/hello.txt"
debugfs -w -R "write $T/hello.txt /hello.txt" "$PART" >/dev/null 2>&1 || {
    echo "ext4mntimg: debugfs write failed" >&2; exit 1; }

rm -f "$OUT"
truncate -s "${MB}M" "$OUT" || exit 1
# -a 1 keeps the explicit first sector (2048 = 1 MiB) instead of realigning.
sgdisk -a 1 -n 1:2048:0 -t 1:8300 -c 1:KURONO-LINUX "$OUT" >/dev/null || {
    echo "ext4mntimg: sgdisk failed" >&2; exit 1; }
dd if="$PART" of="$OUT" bs=1M seek=1 conv=notrunc status=none || exit 1
echo "ext4mntimg: $OUT ($MB MB, partition 1 KURONO-LINUX at lba 2048)"
