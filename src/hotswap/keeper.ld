/* keeper.bin: starts one of two kernels that lie in memory. linked at 0 and position independent,
   it runs wherever it was copied to. */
OUTPUT_FORMAT(elf64-x86-64)
ENTRY(keeper_entry)
SECTIONS
{
    . = 0;
    .text   : { *(.text.first) *(.text .text.*) }
    .rodata : { *(.rodata .rodata.*) }
    .data   : { *(.data .data.*) . = ALIGN(16); }
    .bss    : { *(.bss .bss.* COMMON) . = ALIGN(4096); }
    keeper_end = .;
    /DISCARD/ : { *(.note*) *(.comment) *(.eh_frame*) }
    .init_array : { *(.init_array*) *(.ctors*) }
    ASSERT(SIZEOF(.init_array) == 0, "no constructors in here")
    .rela : { *(.rela*) *(.got*) }
    ASSERT(SIZEOF(.rela) == 0, "position independent means no relocations and no got")
    ASSERT(keeper_end <= 0x10000, "the keeper is larger than HOT_CODE_BYTES (hot.h)")
}
