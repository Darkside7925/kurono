/* kjstub link script: one identity mapped load at 96 MiB, inside the
 * --mem-min/--mem-max window kswitch passes to kexec */
OUTPUT_FORMAT(elf64-x86-64)
ENTRY(_start)

PHDRS
{
	image PT_LOAD FLAGS(7);
}

SECTIONS
{
	. = 0x6000000;
	.mb2 : { KEEP(*(.mb2)) } :image
	.text32 : { *(.text32) } :image
	.text : { *(.text .text.*) } :image
	.rodata : { *(.rodata .rodata.*) } :image
	.data : { *(.data .data.*) } :image
	.bss : { *(.bss .bss.*) *(COMMON) } :image
	/DISCARD/ : { *(.comment) *(.eh_frame) *(.note*) }
}
/* end */
