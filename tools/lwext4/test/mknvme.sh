#!/bin/bash
# mknvme.sh WT OUT - build the nvme ext4 test disk for e4run.sh's `nvme` mode.
#
#   WT   worktree name under $HOME/kw/wt (its build/pack and test disk)
#   OUT  image to write (a COPY of runs/<WT>_disk.img plus one partition)
#
# The disk is the worktree's normal QEMU nvme test disk (GPT, KURONO FAT32
# partition, the pack files) with a second GPT partition named KURONO-LINUX
# holding the same 1 GB ext4 volume tools/lwext4/test/ext4img.sh builds. That is
# the layout a real installed machine has (the installer names the guest's ext4
# partition KURONO-LINUX), and the name is what ForeignParts leaves writable.
#
# Writes OUT.part: "<first_lba> <sectors> <sector_size>" so the runner can
# extract the volume for the host e2fsck after the boot.
set -u
WT=${1:?usage: mknvme.sh WT OUT}
OUT=${2:?usage: mknvme.sh WT OUT}
S=$HOME/kw
W=$S/wt/$WT
SRC=$S/runs/${WT}_disk.img
SZ=${E4SIZE:-1G}

[ -d "$W" ] || { echo "mknvme: no worktree $W" >&2; exit 1; }
for t in sgdisk mkfs.ext4 debugfs e2fsck dd truncate; do
    command -v "$t" >/dev/null || { echo "mknvme: missing $t" >&2; exit 1; }
done

# the base test disk: same freshness rule as ktest.sh (remake when the pack moved)
(
    flock 7
    if [ ! -f "$SRC" ] || [ -n "$(find "$W/build/pack" -newer "$SRC" -type f 2>/dev/null | head -1)" ]; then
        bash $S/mktestdisk.sh "$W/build/pack" "$SRC" > $S/runs/${WT}_mkdisk.log 2>&1 \
            || { echo "mknvme: mktestdisk failed" >&2; tail -5 $S/runs/${WT}_mkdisk.log >&2; exit 1; }
    fi
) 7>$S/runs/.${WT}.disklock || exit 1

T=$(mktemp -d $HOME/kw/runs/mknvme.XXXXXX) || exit 1
trap 'rm -rf "$T"' EXIT

# the ext4 volume: MKNVME_IMG=/path uses a prebuilt volume (feature tests), else
# the same ext4img.sh the sata leg uses.
if [ -n "${MKNVME_IMG:-}" ]; then
    [ -f "$MKNVME_IMG" ] || { echo "mknvme: MKNVME_IMG $MKNVME_IMG not found" >&2; exit 1; }
    cp --sparse=always "$MKNVME_IMG" "$T/ext4.img" || exit 1
else
    bash "$W/tools/lwext4/test/ext4img.sh" "$T/ext4.img" "$SZ" >/dev/null 2>&1 \
        || { echo "mknvme: ext4img failed" >&2; exit 1; }
fi
ESZ=$(stat -c %s "$T/ext4.img")
SECT=$(( ESZ / 512 ))
[ $(( SECT * 512 )) -eq "$ESZ" ] || { echo "mknvme: ext4 image is not a whole sector count" >&2; exit 1; }

# copy the disk, grow it by the volume + 1 MiB, then move the backup GPT to the
# new end (sgdisk -e) before adding the entry.
rm -f "$OUT" "$OUT.part"
cp --sparse=always "$SRC" "$OUT" || { echo "mknvme: copy failed" >&2; exit 1; }
truncate -s $(( $(stat -c %s "$OUT") + ESZ + 1048576 )) "$OUT" || exit 1
sgdisk -e "$OUT" >/dev/null 2>&1 || { echo "mknvme: cannot move the backup gpt" >&2; exit 1; }
FIRST=$(sgdisk -F "$OUT") || { echo "mknvme: no free sector" >&2; exit 1; }
sgdisk -n 0:"$FIRST":$(( FIRST + SECT - 1 )) -t 0:8300 -c 0:KURONO-LINUX "$OUT" >/dev/null 2>&1 \
    || { echo "mknvme: cannot add the KURONO-LINUX entry" >&2; exit 1; }

IDX=$(sgdisk -p "$OUT" | awk '$0 ~ /KURONO-LINUX/ { print $1; exit }')
[ -n "$IDX" ] || { echo "mknvme: the new entry is not in the table" >&2; exit 1; }
START=$(sgdisk -i "$IDX" "$OUT" | awk '/First sector/ { print $3 }')
LAST=$(sgdisk -i "$IDX" "$OUT" | awk '/Last sector/ { print $3 }')
GOT=$(( LAST - START + 1 ))
[ "$GOT" -ge "$SECT" ] || { echo "mknvme: partition is $GOT sectors, need $SECT" >&2; exit 1; }
[ $(( START % 2048 )) -eq 0 ] || { echo "mknvme: partition start $START is not 1 MiB aligned" >&2; exit 1; }

# the volume goes in at the partition start; the partition is at least as big,
# the tail past ESZ stays zero (mkfs only trusts its own superblock backups).
dd if="$T/ext4.img" of="$OUT" bs=1M seek=$(( START / 2048 )) conv=notrunc status=none \
    || { echo "mknvme: dd failed" >&2; exit 1; }

# prove the superblock landed where the kernel will look
MAGIC=$(dd if="$OUT" bs=1 skip=$(( START * 512 + 1024 + 56 )) count=2 status=none | od -An -tx1 | tr -d ' \n')
[ "$MAGIC" = "53ef" ] || { echo "mknvme: ext4 magic not at the partition offset ($MAGIC)" >&2; exit 1; }

echo "$START $SECT 512" > "$OUT.part"
echo "mknvme: $OUT partition $IDX KURONO-LINUX @lba $START, $SECT sectors ($(( ESZ / 1048576 )) MiB)"
