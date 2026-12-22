#ifndef GDT_H
#define GDT_H

#include "types.h"

/* lgdt/lidt operand: the base is 32 bits on i386, 64 bits in long mode. */
typedef struct
{
    uint16_t limit;
    uintptr_t base;
} __attribute__((packed)) gdtr_t;

typedef struct
{
    uint16_t limit_low;
    uint16_t base_low;
    uint8_t  base_mid;
    uint8_t  access;
    uint8_t  granularity;
    uint8_t  base_high;
} __attribute__((packed)) gdt_entry_t;

/*
 * Thread-local storage entries (set_thread_area), the same indexes as
 * Linux i386: 6, 7, 8. Each user process has its own three descriptors,
 * written into the GDT when it is switched to. The x86-64 GDT keeps them
 * there for ia32 processes (its 16-byte TSS descriptor sits at 9-10).
 */
#define GDT_TLS_FIRST 6
#define GDT_TLS_COUNT 3

/* Writes a process's TLS descriptors into the GDT (0 = none: all not present). */
void gdt_load_tls(const uint64_t tls[GDT_TLS_COUNT]);

#ifdef __x86_64__
/*
 * x86-64 processes have their TLS at the FS base (arch_prctl), not in a
 * segment descriptor: loads both bases (canonical user addresses) and null
 * FS/GS selectors. arch/x86/x86_64/syscall.c, which also has syscall_init
 * (the MSRs of the syscall instruction).
 */
void fsgs_load_bases(uint64_t fs_base, uint64_t gs_base);
void syscall_init(void);
#endif

/* Loads the kernel's own GDT (replaces the Stage2 one in low memory). */
void gdt_init(void);
void gdt_get_descriptor(gdtr_t *gdtr);
void gdt_install_tss(void);

#endif