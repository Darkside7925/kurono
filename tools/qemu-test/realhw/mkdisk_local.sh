#!/bin/bash
# mkdisk_local.sh [img] - a copy of mkdisk.sh for this machine. The realhw recipe (/mnt/sda4,
# /mnt/windows) is not on this machine. So this keeps the same GPT table (the backup, KURONO entry p5
# removed) and the same small filesystems, but works entirely under $W with sudo -n losetup, like
# mkdisk.sh. Only the image under $W is written. The read-only backup under /mnt/c is only read.
set -e
W=${W:?set W to the rig work dir}
img=${1:-$W/disk.img}
src=$HOME/kw/kurono-backup-20261125/nvme0n1-gpt-before-delete.bin
[ -r "$src" ] || { echo "mkdisk_local: $src not readable"; exit 1; }
rm -f "$img"; truncate -s 2048408248320 "$img"
sgdisk --load-backup=$src "$img" >/dev/null
sgdisk -d 5 "$img" >/dev/null
LOS=""
cleanup() { for l in $LOS; do sudo -n losetup -d $l 2>/dev/null; done; }
trap cleanup EXIT
mk() { n=$1; s=$2; len=$3; shift 3
  lo=$(sudo -n losetup --find --show --offset $((s*512)) --sizelimit $((len*512)) "$img"); LOS="$LOS $lo"; echo "p$n $lo"
  "$@" "$lo"; echo $lo > "$W/lo$n"; }
mk 1 2048 532480        sudo -n mkfs.vfat -F 32 -n SYSTEM
mk 3 567296 33554432    sudo -n mkfs.vfat -F 32 -n WININSTALL
mk 4 34121728 3395184640 sudo -n mkfs.ntfs -Q -L Windows
mk 6 3484700672 2000896 sudo -n mkfs.vfat -F 32 -n ESPLINUX
mk 7 3486701568 483590144 sudo -n mkfs.ext4 -q -E lazy_itable_init=1,lazy_journal_init=1,nodiscard -L debian
mk 8 3970291712 26408960 sudo -n mkswap
mk 9 3996700672 4096000 sudo -n mkfs.ntfs -Q -L WinRE
for n in 1 6; do sudo -n mkdir -p "$W/rhw$n"; sudo -n mount $(cat "$W/lo$n") "$W/rhw$n"; done
sudo -n mkdir -p "$W/rhw1/EFI/Microsoft/Boot" "$W/rhw1/EFI/Boot" "$W/rhw6/EFI/debian" "$W/rhw6/EFI/BOOT"
echo MZ | sudo -n tee "$W/rhw1/EFI/Microsoft/Boot/bootmgfw.efi" >/dev/null
echo MZ | sudo -n tee "$W/rhw6/EFI/debian/grubx64.efi" >/dev/null
sudo -n umount "$W/rhw1" "$W/rhw6"
sgdisk -p "$img" | tail -12
du -sh "$img"
