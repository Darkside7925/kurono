#!/bin/bash
# run_ext4boot.sh TAG SECS FLAGS [EXT4IMG] - boot build/kurono_base.elf with the
# shared test disk as nvme and an ext4 image as the AHCI disk (the runner in
# kurono_kernel.cpp finds it by s_magic and needs a non-nvme device).
#
# Deliberately does NOT take the smoke.sh flock: it is for interactive work
# where the box is otherwise idle. Serial log: $HOME/kw/runs/<TAG>.log
set -u
TAG=${1:?usage: run_ext4boot.sh TAG SECS FLAGS [EXT4IMG]}
SECS=${2:-120}
FLAGS=${3:-}
IMG=${4:-}
R=$HOME/kw/runs
K=${KERNEL:-$HOME/kw/wt/ext4/build/kurono_base.elf}
D=$R/$TAG.d

mkdir -p "$D"
printf 'insmod all_video\ninsmod multiboot2\ninsmod efi_gop\ninsmod vbe\ninsmod gfxterm\nset gfxmode=auto\nterminal_output gfxterm\nset timeout=0\nset default=0\nmenuentry "t" {\n  set gfxpayload=keep\n  multiboot2 /boot/kurono_base.elf kurono.autologin=1 kurono.apthreads=1 %s\n  boot\n}\n' "$FLAGS" > "$D/grub.cfg"
mkdir -p "$D/boot/grub"; cp "$D/grub.cfg" "$D/boot/grub/grub.cfg"
cp "$K" "$D/boot/kurono_base.elf"
rm -f "$R/$TAG.iso"
grub-mkrescue -o "$R/$TAG.iso" "$D" >/dev/null 2>&1 || { echo "grub failed" >&2; exit 1; }

rm -f "$R/$TAG.log" "$R/$TAG.mon"
cp --sparse=always $HOME/kw/testdisk.img "$R/$TAG.boot.img"
DISKS=(-drive file="$R/$TAG.boot.img",if=none,id=nv0,format=raw -device nvme,drive=nv0,serial=kurono_ext4)
if [ -n "$IMG" ]; then
    cp --sparse=always "$IMG" "$R/$TAG.ext4run.img"
    DISKS+=(-device ich9-ahci,id=ahci -drive file="$R/$TAG.ext4run.img",if=none,id=sata0,format=raw
            -device ide-hd,drive=sata0,bus=ahci.0)
fi

timeout -s KILL "$SECS" qemu-system-x86_64 -M q35 -enable-kvm -cpu host -smp 4 -m 3G \
  -boot d -cdrom "$R/$TAG.iso" "${DISKS[@]}" \
  -netdev user,id=n0 -device e1000,netdev=n0 \
  -vga std -global VGA.vgamem_mb=64 -display none -no-reboot \
  -serial file:"$R/$TAG.log" -monitor unix:"$R/$TAG.mon",server,nowait >/dev/null 2>&1
echo "run_ext4boot: $TAG done serial=$(wc -c <"$R/$TAG.log" 2>/dev/null) bytes"
