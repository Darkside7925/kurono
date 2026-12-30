/* hyper.bin: ring -1, linked on its own so that nothing of kurono can be called. */
OUTPUT_FORMAT(elf64-x86-64)
ENTRY(hv_entry)
SECTIONS
{
    . = 0xFFFFFFFF80000000;
    .text   : { *(.text.first) *(.text .text.*) . = ALIGN(4096); }
    hv_text_end = .;
    .rodata : { *(.rodata .rodata.*) . = ALIGN(4096); }
    hv_rodata_end = .;
    .data   : { *(.data .data.*) . = ALIGN(16); }
    .bss    : { *(.bss .bss.* COMMON) . = ALIGN(4096); }
    hv_image_end = .;
    /DISCARD/ : { *(.note*) *(.comment) *(.eh_frame*) }
    ASSERT(SIZEOF(.init_array) == 0, "no constructors in here")
    .init_array : { *(.init_array*) *(.ctors*) }
}
