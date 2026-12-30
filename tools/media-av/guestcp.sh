#!/bin/bash
# guestcp.sh SRC DST_IN_GUEST [mode]: copy a file into base_media.img's alpine rootfs
cd $HOME/kw/scratch/media_av
sudo mount -o loop,offset=$((133120*512)),uid=1000,gid=1000 base_media.img mnt_fat || exit 1
sudo mount -o loop mnt_fat/ALPINE.IMG mnt_alp || { sudo umount mnt_fat; exit 1; }
sudo cp "$1" "mnt_alp$2"; sudo chmod ${3:-755} "mnt_alp$2"
sudo sync; sudo umount mnt_alp mnt_fat
