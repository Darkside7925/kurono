#!/bin/bash
# mkhome - build the QEMU test disk for the on-disk /home proof (kurono.homeext4=1).
#
#   tools/lwext4/test/mkhome.sh
#
# It takes the worktree's own test disk (runs/<worktree>_disk.img, built by
# mktestdisk.sh if missing: GPT with one FAT32 KURONO partition) and appends a 1 GiB
# partition named KURONO-HOME, formatted ext4, with the directory /home/user/ext4 on
# it. The kernel's HomeExt4::MountFromGpt finds it by GPT name + ext4 superblock and
# mounts it through the one Ext4 instance; a subtree that exists ONLY on this volume is
# served from it, so ring-3 files under /home/user/ext4 land here and never in KVFS.
#
# Never touches a real disk: everything is a file this script creates/copies. Needs
# sgdisk, mkfs.ext4, debugfs, e2fsck (e2fsprogs), truncate.
#
# env: BASE=<base disk>  OUT=<home disk>  HOMEMB=<MiB, default 1024>
set -u
W=$(git rev-parse --show-toplevel 2>/dev/null) || { echo "run inside the worktree"; exit 1; }
NAME=$(basename "$W")
R=$HOME/kw/runs
BASE=${BASE:-$R/${NAME}_disk.img}
OUT=${OUT:-$R/${NAME}_home.img}
HOMEMB=${HOMEMB:-1024}

fail() { echo "MKHOME: FAIL $*"; exit 1; }
for t in sgdisk mkfs.ext4 debugfs dd truncate; do
    command -v "$t" >/dev/null || fail "missing $t"
done

if [ ! -f "$BASE" ]; then
    echo "mkhome: base $BASE missing, building it"
    bash $HOME/kw/mktestdisk.sh "$W/build/pack" "$BASE" >/dev/null 2>&1 || fail "mktestdisk"
fi

# build helper files under runs/ (WSL /tmp is a small RAM tmpfs - never put images there)
WORK=$(mktemp -d "$R/mkhome.XXXXXX") || fail "mktemp"
trap 'rm -rf "$WORK"' EXIT

cp --sparse=always "$BASE" "$OUT" || fail "copy base -> out"
truncate -s +${HOMEMB}M "$OUT" || fail "grow image"
# move the backup GPT to the new end, then add the partition (sgdisk aligns to 1 MiB)
sgdisk -e "$OUT" >/dev/null 2>&1 || fail "sgdisk -e"
sgdisk -n 2:0:+${HOMEMB}M -t 2:8300 -c 2:KURONO-HOME "$OUT" >/dev/null 2>&1 || fail "sgdisk -n"
START=$(sgdisk -i 2 "$OUT" | awk '/First sector:/{print $3}')
[ -n "${START:-}" ] || fail "no partition 2 start"

# the filesystem, built in a file and dd'd into the partition (no loop device)
truncate -s ${HOMEMB}M "$WORK/fs.img" || fail "truncate fs"
mkfs.ext4 -q -F -L KURONO-HOME "$WORK/fs.img" || fail "mkfs.ext4"
for d in /home /home/user /home/user/ext4; do
    debugfs -w -R "mkdir $d" "$WORK/fs.img" >/dev/null 2>&1 || fail "debugfs mkdir $d"
done
e2fsck -fn "$WORK/fs.img" >/dev/null 2>&1 || fail "fresh fs is not clean"
dd if="$WORK/fs.img" of="$OUT" bs=512 seek="$START" conv=notrunc status=none || fail "dd fs into partition"

# prove it round-trips
dd if="$OUT" of="$WORK/chk.img" bs=512 skip="$START" count=$((HOMEMB * 2048)) status=none || fail "dd out"
e2fsck -fn "$WORK/chk.img" >/dev/null 2>&1 || fail "partition copy is not clean"

echo "MKHOME: PASS $OUT"
echo "  KURONO-HOME: partition 2 at lba $START, ${HOMEMB} MiB ext4, /home/user/ext4 present"
sgdisk -p "$OUT" | sed -n '/^Number/,$p'
