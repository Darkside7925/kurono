# builds kjstub.elf, the kexec jump round trip test image
# make OUT=/mnt/sda4/kw/warmswitch/qemu
OUT ?= .
CC ?= gcc
CFLAGS := -m64 -O2 -ffreestanding -fno-pic -fno-pie -fno-stack-protector \
	-mno-red-zone -mno-sse -mno-mmx -mno-sse2 -mcmodel=small -nostdlib \
	-fno-asynchronous-unwind-tables -Wall -Wextra

all: $(OUT)/kjstub.elf

$(OUT)/kjstub.o: kjstub.S
	$(CC) $(CFLAGS) -c $< -o $@

$(OUT)/kjstub_main.o: kjstub.c
	$(CC) $(CFLAGS) -c $< -o $@

$(OUT)/kjstub.elf: $(OUT)/kjstub.o $(OUT)/kjstub_main.o kjstub.ld
	ld -nostdlib -no-pie -z max-page-size=0x1000 -T kjstub.ld -o $@ \
		$(OUT)/kjstub.o $(OUT)/kjstub_main.o

clean:
	rm -f $(OUT)/kjstub.o $(OUT)/kjstub_main.o $(OUT)/kjstub.elf

.PHONY: all clean
# end
