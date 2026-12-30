#!/bin/bash
# updstick.sh "extra flags"  -> rebuild setup efi with flags and put it on stick.img
cd /mnt/sda4/kw/realhw
./mkefi.sh setup_auto.efi "$1" >/dev/null || exit 1
mcopy -o -i stick.img setup_auto.efi ::EFI/BOOT/BOOTX64.EFI && echo stick updated: $1
