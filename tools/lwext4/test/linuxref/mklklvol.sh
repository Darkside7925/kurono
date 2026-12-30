#!/bin/bash
# mklklvol.sh WT OUT - a QEMU-only nvme test disk for the LKL/own-driver bench.
#
#   WT   worktree name under $HOME/kw/wt (its build/pack and test disk)
#   OUT  image to write: a copy of runs/<WT>_disk.img (GPT + KURONO FAT32) plus
#        TWO 256 MB ext4 partitions with identical content:
#          KURONO-LINUX  Kurono's own ext4 driver (the name the runner and
#                        ForeignParts know; written through `mount -t ext4`)
#          LINUXDATA     LKL via klkl (klkl refuses the KURONO/KURONO-LINUX
#                        labels outright: src/linux/klkl_mount.cpp:469/432)
# Seeded: /seed/f0..f1999 (512 B each), /docs/hello.txt, and an empty /bench -
# pre-created because a create directly in the ext4 root is not reachable
# through KLS (KVFS owns "/", see NOTES-home.md in ext4-home).
# Writes OUT.part: one "LABEL first_lba sectors 512" line per partition.
#
# Image files only, never a real disk.
set -u
WT=${1:?usage: mklklvol.sh WT OUT}
OUT=${2:?usage: mklklvol.sh WT OUT}
S=$HOME/kw
R=$S/runs
W=$S/wt/$WT
SRC=$R/${WT}_disk.img
SEED=${SEED:-$R/lklvol-seed}
SZ=${LKLVOL:-256M}

[ -d "$W" ] || { echo "mklklvol: no worktree $W" >&2; exit 1; }
for t in sgdisk mkfs.ext4 e2fsck dd truncate python3; do
    command -v "$t" >/dev/null || { echo "mklklvol: missing $t" >&2; exit 1; }
done

(
    flock 7
    if [ ! -f "$SRC" ] || [ -n "$(find "$W/build/pack" -newer "$SRC" -type f 2>/dev/null | head -1)" ]; then
        bash $S/mktestdisk.sh "$W/build/pack" "$SRC" > $R/${WT}_mkdisk.log 2>&1 \
            || { echo "mklklvol: mktestdisk failed" >&2; tail -5 $R/${WT}_mkdisk.log >&2; exit 1; }
    fi
) 7>$R/.${WT}.disklock || exit 1

makevol(){   # makevol FILE LABEL
    local f=$1 l=$2
    [ -f "$f" ] && return 0
    if [ ! -d "$SEED" ]; then
        mkdir -p "$SEED/seed" "$SEED/docs" "$SEED/bench"
        python3 -c 'import sys
d=sys.argv[1]
for i in range(2000):
    open("%s/seed/f%d" % (d,i),"wb").write(bytes(((i*7+j)&255) for j in range(512)))
open("%s/docs/hello.txt" % d,"w").write("hello from the lkl volume\n")
open("%s/src1m.bin" % d,"wb").write(bytes(1024*1024))' "$SEED"
    fi
    rm -f "$f"
    mkfs.ext4 -q -F -b 4096 -L "$l" -d "$SEED" "$f" "$SZ" || { echo "mklklvol: mkfs $l failed" >&2; exit 1; }
    e2fsck -fn "$f" >/dev/null 2>&1 || { echo "mklklvol: $l not clean after mkfs" >&2; exit 1; }
}
VOWN=${VOWN:-$R/lklvol-own.ext4}
VLINUX=${VLINUX:-$R/lklvol.ext4}
makevol "$VOWN" KURONO-LINUX
makevol "$VLINUX" LINUXDATA
rm -rf "$SEED"

rm -f "$OUT" "$OUT.part"
cp --sparse=always "$SRC" "$OUT" || { echo "mklklvol: copy failed"; exit 1; }
truncate -s $(( $(stat -c %s "$OUT") + $(stat -c %s "$VOWN") + $(stat -c %s "$VLINUX") + 2097152 )) "$OUT" || exit 1
sgdisk -e "$OUT" >/dev/null 2>&1 || { echo "mklklvol: cannot move the backup gpt"; exit 1; }

addpart(){   # addpart FILE LABEL
    local f=$1 l=$2
    local sect=$(( $(stat -c %s "$f") / 512 ))
    local first idx start last
    first=$(sgdisk -F "$OUT") || { echo "mklklvol: no free sector" >&2; exit 1; }
    sgdisk -n 0:"$first":$(( first + sect - 1 )) -t 0:8300 -c 0:"$l" "$OUT" >/dev/null 2>&1 \
        || { echo "mklklvol: cannot add $l" >&2; exit 1; }
    idx=$(sgdisk -p "$OUT" | awk -v l="$l" '$0 ~ l { print $1; exit }')
    start=$(sgdisk -i "$idx" "$OUT" | awk '/First sector/ { print $3 }')
    last=$(sgdisk -i "$idx" "$OUT" | awk '/Last sector/ { print $3 }')
    dd if="$f" of="$OUT" bs=512 seek="$start" conv=notrunc,sparse status=none || exit 1
    echo "$l $start $(( last - start + 1 )) 512" >> "$OUT.part"
    echo "mklklvol: partition $idx $l at lba $start, $(( last - start + 1 )) sectors"
}
addpart "$VOWN" KURONO-LINUX
addpart "$VLINUX" LINUXDATA
sgdisk -p "$OUT" | awk '/^Number|^ +[0-9]+/'
