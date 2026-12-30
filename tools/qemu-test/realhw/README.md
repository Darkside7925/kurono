Rig for the setup on a copy of a real disk layout. Everything runs on an image; never point
any of it at a real disk.

- `mkdisk.sh [img]`: sparse 1.9 TB image, the table from `kw/kurono-backup-20261125/nvme0n1-gpt-before-delete.bin`
  (`sgdisk --load-backup`), the old KURONO entry removed (`sgdisk -d 5`), small filesystems in the other partitions
  (loop devices, sudo). Keep the image on an ext4 disk: ntfs-3g cannot report holes, so hashing reads 2 TB.
- `mkbroken.sh`: that disk plus the half-made KURONO partition (gpt entry, boot sector, nothing else).
- `mkefi.sh OUT.efi "flags"`: the setup EFI with extra boot flags (`kurono.installer.auto=1`, ...), `updstick.sh`
  puts it on `stick.img` (a 300 MB FAT image, EFI/BOOT/BOOTX64.EFI). `mk.sh` = the Makefile call with the Debian gnu-efi paths.
- `run.sh TAG` boots stick + nvme under OVMF (KVM); `VGA="-vga none -device VGA,id=v0 -device bochs-display,id=v1 ..."`
  gives several outputs. `run_inst.sh` boots the nvme alone (first boot of the installed disk).
- `snap.sh TAG out.png [device]` screendump, `qclick.py` abs tablet clicks, `qrel.py` relative mouse, `key.sh` keys.
- `hashparts.py IMG` / `check.sh IMG`: sha256 of the data of every partition and both GPT copies, fsck.fat -n and
  the file list of the new KURONO partition.
Scripts assume the work dir /mnt/sda4/kw/realhw.
