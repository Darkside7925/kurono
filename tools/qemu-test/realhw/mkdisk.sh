#!/bin/bash
# builds the test disk with the same partition table as the real one (backup restored, KURONO
# entry p5 removed), with small filesystems.
set -e
D=/mnt/sda4/kw/realhw
img=${1:-$D/disk.img}
rm -f $img; truncate -s 2048408248320 $img
sgdisk --load-backup=$HOME/kw/kurono-backup-20261125/nvme0n1-gpt-before-delete.bin $img >/dev/null
sgdisk -d 5 $img >/dev/null
LOS=""
mk() { n=$1; s=$2; len=$3; shift 3
  lo=$(sudo -n losetup --find --show --offset $((s*512)) --sizelimit $((len*512)) $img); LOS="$LOS $lo"; echo "p$n $lo"
  eval "$@ $lo" ; echo $lo > $D/lo$n; }
mk 1 2048 532480 sudo -n mkfs.vfat -F 32 -n SYSTEM
mk 3 567296 33554432 sudo -n mkfs.vfat -F 32 -n WININSTALL
mk 4 34121728 3395184640 sudo -n mkfs.ntfs -Q -L Windows
mk 6 3484700672 2000896 sudo -n mkfs.vfat -F 32 -n ESPLINUX
mk 7 3486701568 483590144 sudo -n mkfs.ext4 -q -E lazy_itable_init=1,lazy_journal_init=1,nodiscard -L debian
mk 8 3970291712 26408960 sudo -n mkswap
mk 9 3996700672 4096000 sudo -n mkfs.ntfs -Q -L WinRE
for n in 1 6; do sudo -n mkdir -p /mnt/rhw$n; sudo -n mount $(cat $D/lo$n) /mnt/rhw$n; done
sudo -n mkdir -p /mnt/rhw1/EFI/Microsoft/Boot /mnt/rhw1/EFI/Boot /mnt/rhw6/EFI/debian /mnt/rhw6/EFI/BOOT
echo MZ | sudo -n tee /mnt/rhw1/EFI/Microsoft/Boot/bootmgfw.efi >/dev/null
echo MZ | sudo -n tee /mnt/rhw6/EFI/debian/grubx64.efi >/dev/null
sudo -n umount /mnt/rhw1 /mnt/rhw6
sudo -n losetup -d $LOS
sgdisk -p $img | tail -12
du -sh $img
