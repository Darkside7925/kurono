#!/bin/bash
# disk.data = disk.orig + a gpt entry named KURONO holding a healthy FAT32 data volume with a file (must be refused)
set -e
D=/mnt/sda4/kw/realhw
cp --sparse=always $D/disk.orig $D/disk.data
sgdisk -n 5:3429306368:3444117503 -t 5:0700 -c 5:KURONO $D/disk.data >/dev/null
lo=$(sudo -n losetup --find --show --offset $((3429306368*512)) --sizelimit $((14811136*512)) $D/disk.data)
sudo -n mkfs.vfat -F 32 -n DATA $lo >/dev/null
sudo -n mkdir -p /mnt/rhw5; sudo -n mount $lo /mnt/rhw5; echo precious | sudo -n tee /mnt/rhw5/photos.txt >/dev/null; sudo -n umount /mnt/rhw5; sudo -n losetup -d $lo
