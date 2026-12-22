ENTRY(_start)

SECTIONS
{
    /* 물리 1MB에 올라감 (Stage2가 ELF의 p_paddr = AT(...)대로 복사) */
    . = 0xC0100000;

    .text : AT(ADDR(.text) - 0xC0000000)
    {
        *(.text)
    }

    .rodata : AT(ADDR(.rodata) - 0xC0000000)
    {
        *(.rodata)
    }

    .data : AT(ADDR(.data) - 0xC0000000)
    {
        *(.data)
    }

    .bss : AT(ADDR(.bss) - 0xC0000000)
    {
        *(COMMON)
        *(.bss)
    }

    _kernel_end = .;

    /DISCARD/ : { *(.note*) *(.comment) *(.eh_frame*) }
}

/* kernel/entry.asm의 첫 페이지 테이블이 물리 0~4MB만 매핑함. BSS까지 그 안에 있어야 함 */
ASSERT(_kernel_end - 0xC0000000 <= 0x400000, "kernel image (incl. BSS) is larger than the 4MB boot mapping")