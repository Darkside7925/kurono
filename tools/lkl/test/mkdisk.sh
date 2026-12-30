#!/bin/bash
# mkdisk.sh: the partition test disk. a copy of the selfhost base.img (FAKEWIN +
# KURONO) grown by 3.4 GB with p3 WINDATA (NTFS, 3 GB: offsets past 2 GB) and p4
# LINUXDATA (ext4, 256 MB), both filled from SEED. needs mkntfs, ntfs-3g (sudo -n,
# loop mount of the image file only), mkfs.ext4, sgdisk. image files only, never
# a real disk.
set -euo pipefail
D=${D:-/mnt/sda4/kw/lkl/disks}; SEED=${SEED:-$HOME/kw/imggen/tmp/lkl/seed}
BASE=${BASE:-/mnt/sda4/kw/selfhost/base.img}
mkdir -p "$D"; cd "$D"
cp --sparse=always "$BASE" lklbase.img
truncate -s +3400M lklbase.img
sgdisk -e lklbase.img >/dev/null
sgdisk -n3:0:+3G -t3:0700 -c3:WINDATA -n4:0:+256M -t4:8300 -c4:LINUXDATA lklbase.img >/dev/null
S3=$(sgdisk -i 3 lklbase.img | awk '/First sector/{print $3}'); S4=$(sgdisk -i 4 lklbase.img | awk '/First sector/{print $3}')
truncate -s 3G p1.img
mkntfs -F -q -Q -L WINDATA -p "$S3" -H 255 -S 63 p1.img
M=$(mktemp -d)
sudo -n ntfs-3g -o loop p1.img "$M"; sudo -n cp -r "$SEED"/. "$M"/
sudo -n dd if=/dev/urandom of="$M/far.bin" bs=1M count=4 status=none; sudo -n umount "$M"; rmdir "$M"
mkfs.ext4 -q -F -L LINUXDATA -d "$SEED" p2.img 256M
dd if=p1.img of=lklbase.img bs=512 seek="$S3" conv=notrunc,sparse status=none
dd if=p2.img of=lklbase.img bs=512 seek="$S4" conv=notrunc,sparse status=none
PARTS="3 4" "$(dirname "$0")/hashp.sh" lklbase.img | tee hash.base
