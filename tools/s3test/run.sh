#!/bin/bash
# s3test: sleep to ram without the rest of the kernel. builds system/suspend.cpp,
# boot/s3_cpu.asm and boot/ap_trampoline.asm into a kernel of a few kb and lets qemu sleep
# with it. run.sh [CPUS] [ROUNDS] [qemu args...]
set -e
H=$(cd "$(dirname "$0")" && pwd); S=$H/../../src; B=$(mktemp -d); trap 'rm -rf $B' EXIT
N=${1:-1}; R=${2:-2}; shift 2 2>/dev/null || true
CF="-std=c++17 -ffreestanding -O2 -Wall -Wno-unused-function -fno-exceptions -fno-rtti -fno-stack-protector -fno-use-cxa-atexit -mno-red-zone -m64 -mcmodel=large -fno-pie -I$S -I$B -DWANT=$N -DROUNDS=$R"
awk '/minimal acpi fadt locator/{on=1; print "namespace {"} /^bool HAL::AcpiReset/{on=0} on' $S/hal/hal.cpp > $B/acpi_part.inc
nasm -f elf64 $H/start.asm -o $B/start.o
nasm -f elf64 $S/boot/s3_cpu.asm -o $B/s3.o
nasm -f bin $S/boot/ap_trampoline.asm -o $B/ap_trampoline.bin
(cd $B && objcopy -I binary -O elf64-x86-64 -B i386:x86-64 ap_trampoline.bin tr.o)
g++ $CF -c $S/system/suspend.cpp -o $B/suspend.o
g++ $CF -c $H/harness.cpp -o $B/h.o
cat > $B/l.ld <<'L'
ENTRY(_start)
SECTIONS { . = 0x100000; kernel_start = .; kernel_phys_start = .;
 .text : { *(.mb) *(.text*) } .rodata : { *(.rodata*) }
 . = 0x400000; .data : { *(.data*) } .bss : { *(.bss*) *(COMMON) } kernel_end = .; /DISCARD/ : { *(.eh_frame*) *(.note*) *(.comment) } }
L
ld -n -T $B/l.ld -o $B/k64 $B/start.o $B/h.o $B/suspend.o $B/s3.o $B/tr.o
objcopy -O elf32-i386 $B/k64 $B/k32
# from a cd and not with -kernel: that one loads the file again at the wake, over our tables
mkdir -p $B/iso/boot/grub; cp $B/k32 $B/iso/boot/k
printf 'set timeout=0\nmenuentry t {\n multiboot /boot/k\n boot\n}\n' > $B/iso/boot/grub/grub.cfg
grub-mkrescue -o $B/t.iso $B/iso > /dev/null 2>&1
timeout ${T:-60} qemu-system-x86_64 ${ACCEL:--enable-kvm -cpu host} -smp $N -m 128M -display none -vga std -no-reboot \
  -global PIIX4_PM.disable_s3=0 -global ICH9-LPC.disable_s3=0 -serial file:$B/log -boot d -cdrom $B/t.iso "$@" || true
cat $B/log; grep -q '\[s3test\] PASS' $B/log
