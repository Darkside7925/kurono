#!/bin/bash
# run_mini.sh OUTDIR "h=1 n=4 [t=1]" [seconds]: builds the mini kernel and boots it in qemu
# with nested vt-x. h: hypervisor on, n: cpus, t: end with a triple fault.
set -e
cd "$(dirname "$0")"; SRC=$(readlink -f ../..); O=$1; A=$2; mkdir -p "$O"
# LATE=1: every cpu takes 7 ms to see a stop signal, so a second one is on its way already
if [ -n "$LATE" ]; then rm -f "$SRC/../build/hyper/hyper.bin"; make -s -C "$SRC" HYPER_TEST=-DHV_TEST_LATE ../build/hyper/hyper_embed.o; trap 'rm -f "$SRC/../build/hyper/hyper.bin"' EXIT
else make -s -C "$SRC" ../build/hyper/hyper_embed.o; fi
nasm -f bin "$SRC/boot/ap_trampoline.asm" -o "$O/ap_trampoline.bin"
nasm -f elf64 -I"$O/" mini.asm -o "$O/mini_asm.o"
F="-std=c++17 -ffreestanding -O2 -Wall -Wextra -fno-exceptions -fno-rtti -fno-stack-protector -mno-red-zone -mcmodel=large -fno-pie -fno-asynchronous-unwind-tables -I$SRC"
for f in mini.cpp ../load.cpp ../selftest.cpp; do g++ $F -c $f -o "$O/$(basename $f .cpp).o"; done
printf 'ENTRY(_start) SECTIONS { . = 0x200000; kernel_start = .; kernel_phys_start = .; .text : { kernel_text_start = .; *(.mb) *(.text*) kernel_text_end = .; } . = ALIGN(4096); .rodata : { kernel_const_start = .; *(.rodata*) } kernel_const_end = .; . = ALIGN(4096); .data : { kernel_data_start = .; *(.data*) kernel_data_end = .; } . = ALIGN(4096); kernel_boot_start = .; .bt : { LONG(0) . = ALIGN(4096); } kernel_boot_zero = .; .bz : { LONG(0) . = ALIGN(4096); hyper_mbi = .; . += 0x4000; } kernel_boot_end = .; .bss : { bss_start = .; *(.bss*) *(COMMON) *(.lbss*) bss_end = .; } kernel_end = .; }' > "$O/mini.ld"
ld -T "$O/mini.ld" -nostdlib -z noexecstack --no-warn-rwx-segments -o "$O/mini64.elf" "$O"/mini_asm.o "$O"/mini.o "$O"/load.o "$O"/selftest.o "$SRC/../build/hyper/hyper_embed.o"
objcopy -O elf32-i386 "$O/mini64.elf" "$O/mini.elf"
N=$(echo "$A" | sed -n 's/.*n=\([0-9]\).*/\1/p')
rm -f "$O/shot.ppm"
MON="-monitor none"; [ -n "$SHOT" ] && MON="-monitor unix:$O/mon,server,nowait"
[ -n "$SHOT" ] && ( sleep "$SHOT"; printf "screendump $O/shot.ppm\nsendkey a\n" | python3 -c "import socket,sys,time;s=socket.socket(socket.AF_UNIX);s.connect(sys.argv[1]);[(s.send((l+chr(10)).encode()),time.sleep(1)) for l in sys.stdin.read().split(chr(10)) if l]" "$O/mon" ) &
M=""; case "$A" in *i=2*) M="-machine q35 -device edu";; *i=1*) M="-machine q35,kernel-irqchip=split -device intel-iommu,aw-bits=${AW:-48} -device edu";; esac
case "$A" in *k=0*) M="$M -machine i8042=off";; esac      # a pc without the old keyboard controller
timeout "${3:-20}" qemu-system-x86_64 $M -enable-kvm -cpu host -smp "${N:-1}" -m 256M -kernel "$O/mini.elf" -append "$A" \
  -display none -no-reboot -device isa-debug-exit,iobase=0xf4,iosize=4 -serial file:"$O/log" $MON || true
cat "$O/log"
