/*
 * User programs: loaded by kernel/elf_loader.c into their own address space.
 * i386 ones at 0x08048000; x86-64 ones where the Makefile says (-Ttext-segment).
 */
ENTRY(_start)

SECTIONS
{
    . = SEGMENT_START("text-segment", 0x08048000);

    .text : { *(.text.start) *(.text*) }
    .rodata : { *(.rodata*) }

    . = ALIGN(4096);
    .data : { *(.data*) }
    .bss : { *(COMMON) *(.bss*) }

    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
