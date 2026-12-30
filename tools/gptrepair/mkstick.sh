#!/bin/bash
# mkstick.sh OUTSTICK FLAGS: setup stick from this worktree
set -e
W=${W:-$HOME/kw/wt/gptfix}
OUT=${1:?out}
FLAGS=${2:-}
sz=$(stat -c%s "$W/build/kurono.elf"); mb=$(( (sz + $(stat -c%s "$W/build/kurono_base.elf")) / 1048576 + 32 ))
T=$(mktemp -d $HOME/kw/runs/gpst.XXXXXX)
trap 'rm -rf "$T"' EXIT
truncate -s $((mb * 1048576)) "$T/spart"; mkfs.fat -F 32 -n KURONOSET "$T/spart" >/dev/null
export MTOOLS_SKIP_CHECK=1
mmd -i "$T/spart" ::EFI ::EFI/BOOT ::boot
mcopy -i "$T/spart" "${EFI_LOADER:-$W/build/boot/kurono_setup_file.efi}" ::EFI/BOOT/BOOTX64.EFI
mcopy -i "$T/spart" "$W/build/kurono.elf" ::boot/kurono.elf
mcopy -i "$T/spart" "$W/build/kurono_base.elf" ::boot/kurono_base.elf
python3 "$W/tools/kboot/mkkboot.py" "$T/KBOOT.CFG"
printf '%s\n' "$FLAGS" > "$T/KFLAGS.TXT"
mcopy -i "$T/spart" "$T/KBOOT.CFG" ::KBOOT.CFG
mcopy -i "$T/spart" "$T/KFLAGS.TXT" ::KFLAGS.TXT
rm -f "$OUT"
truncate -s $(( (mb + 2) * 1048576 )) "$OUT"
sgdisk -o -n 1:2048:+$((mb * 2048)) -t 1:ef00 -c 1:SETUP "$OUT" >/dev/null
dd if="$T/spart" of="$OUT" bs=1M seek=1 conv=notrunc status=none
