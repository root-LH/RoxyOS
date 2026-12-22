#ifndef TSS_H
#define TSS_H

#include "types.h"

#ifdef __x86_64__

/*
 * The 64-bit TSS holds no registers: the stack for entering ring 0 (rsp0)
 * and the interrupt stacks (IST) that some exceptions always switch to.
 */
typedef struct
{
    uint32_t reserved0;
    uint64_t rsp0;
    uint64_t rsp1;
    uint64_t rsp2;
    uint64_t reserved1;
    uint64_t ist[7];            /* IST1 ~ IST7 */
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iomap_base;
} __attribute__((packed)) tss_entry_t;

/* IST slots (1-based, as in an IDT gate). */
#define IST_DOUBLE_FAULT 1
#define IST_NMI          2
#define IST_MACHINE_CHECK 3

#else

typedef struct
{
    uint32_t prev_tss;
    uint32_t esp0;
    uint32_t ss0;

    uint32_t esp1;
    uint32_t ss1;

    uint32_t esp2;
    uint32_t ss2;

    uint32_t cr3;
    uint32_t eip;
    uint32_t eflags;

    uint32_t eax;
    uint32_t ecx;
    uint32_t edx;
    uint32_t ebx;

    uint32_t esp;
    uint32_t ebp;
    uint32_t esi;
    uint32_t edi;

    uint32_t es;
    uint32_t cs;
    uint32_t ss;
    uint32_t ds;
    uint32_t fs;
    uint32_t gs;

    uint32_t ldt;
    uint16_t trap;
    uint16_t iomap_base;

} __attribute__((packed)) tss_entry_t;

#endif

extern tss_entry_t tss;

void tss_init(void);
/* The kernel stack the CPU switches to when an interrupt arrives in ring 3. */
void tss_set_kernel_stack(uintptr_t stack);
void tss_flush(void);

#endif