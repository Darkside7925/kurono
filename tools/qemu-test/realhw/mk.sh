#!/bin/bash
# usage: mk.sh target...
cd $HOME/kurono/.claude/worktrees/determined-kepler-6af012/src
export KURONO_KERNEL_BASE=0x14000000 KURONO_SETUP_VIDEO=${KURONO_SETUP_VIDEO:-0}
L=/bedrock/strata/debian/usr/lib/x86_64-linux-gnu
make -j20 "$@" EFI_LDS=$L/elf_x86_64_efi.lds EFI_CRT0=$L/crt0-efi-x86_64.o "EFI_LIBS=-L $L -lgnuefi -lefi"
