#!/bin/bash
# disk.broken = disk.orig + his half-made KURONO partition: gpt entry p5 (7.1 GB), valid fat32 boot sector (+backup), everything else zero
set -e
D=/mnt/sda4/kw/realhw
cp --sparse=always $D/disk.orig $D/disk.broken
sgdisk -n 5:3429306368:3444117503 -t 5:0700 -c 5:KURONO $D/disk.broken >/dev/null
S=3429306368; N=14811136
lo=$(sudo -n losetup --find --show --offset $((S*512)) --sizelimit $((N*512)) $D/disk.broken)
sudo -n mkfs.vfat -F 32 -s 8 -R 32 -n KURONO $lo >/dev/null
# zero FSINFO, both FATs and the root cluster; keep sector 0 and the backup boot sector 6
fat=$(sudo -n dd if=$lo bs=1 skip=36 count=4 2>/dev/null | od -An -tu4 | tr -d ' ')
echo "fat sectors $fat"
sudo -n dd if=/dev/zero of=$lo bs=512 seek=1 count=5 conv=notrunc 2>/dev/null
sudo -n dd if=/dev/zero of=$lo bs=512 seek=7 count=$((32-7+2*fat+8)) conv=notrunc 2>/dev/null
sudo -n losetup -d $lo
sgdisk -p $D/disk.broken | tail -10
fsck.fat -n -r $D/disk.broken 2>&1 | head -2 || true
