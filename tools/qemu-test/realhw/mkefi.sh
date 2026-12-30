#!/bin/bash
# usage: mkefi.sh OUT.efi "extra flags"   (rebuilds from build/boot/setup_embed/kernel_embed.o)
S=$HOME/kurono/.claude/worktrees/determined-kepler-6af012
L=/bedrock/strata/debian/usr/lib/x86_64-linux-gnu
W=/mnt/sda4/kw/realhw
gcc -I/usr/include/efi -I/usr/include/efi/x86_64 -ffreestanding -fno-stack-protector -fpic -fshort-wchar -mno-red-zone \
  -DKURONO_EFI_CMDLINE="\"efi kurono.installer=1 kurono.autologin=1 $2\"" -c $S/src/boot/efi_loader.c -o $W/ef.o || exit 1
ld -nostdlib -znocombreloc -shared -Bsymbolic -T $L/elf_x86_64_efi.lds $L/crt0-efi-x86_64.o $W/ef.o $S/build/boot/setup_embed/kernel_embed.o -L $L -lgnuefi -lefi -o $W/ef.so || exit 1
objcopy -j .text -j .sdata -j .data -j .rodata -j .dynamic -j .dynsym -j .rel -j .rela -j '.rel.*' -j '.rela.*' -j .reloc -O pei-x86-64 --subsystem efi-app $W/ef.so $1
ls -la $1
