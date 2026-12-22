OUTPUT_FORMAT(elf64-x86-64)
ENTRY(_start)

/* 커널 이미지는 -2GB에 링크하고(-mcmodel=kernel) 물리 1MB에 올림. Stage2가 p_paddr = AT(...)대로 복사 */
KERNEL_VMA = 0xFFFFFFFF80000000;

SECTIONS
{
    . = KERNEL_VMA + 0x100000;
    _kernel_start = .;

    .text : AT(ADDR(.text) - KERNEL_VMA)
    {
        *(.text .text.*)
    }

    /* 경계는 페이지 단위: 코드는 읽기·실행, .rodata는 읽기, 나머지는 읽기·쓰기 (paging_init) */
    . = ALIGN(4096);
    _text_end = .;

    .rodata : AT(ADDR(.rodata) - KERNEL_VMA)
    {
        *(.rodata .rodata.*)
    }

    . = ALIGN(4096);
    _rodata_end = .;

    .data : AT(ADDR(.data) - KERNEL_VMA)
    {
        *(.data .data.*)
    }

    .bss : AT(ADDR(.bss) - KERNEL_VMA)
    {
        *(COMMON)
        *(.bss .bss.*)
    }

    _kernel_end = .;

    /DISCARD/ : { *(.note*) *(.comment) *(.eh_frame*) }
}

/* Stage2는 커널 파일을 물리 16MB(KERNEL_STAGING, boot/layout.inc)에 읽어 두고 세그먼트를 복사함 */
ASSERT(_kernel_end - KERNEL_VMA <= 0x1000000, "kernel image (incl. BSS) reaches KERNEL_STAGING")
