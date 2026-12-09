#ifndef GDT_H
#define GDT_H

#include "types.h"

typedef struct
{
    uint16_t limit;
    uint32_t base;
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
 * written into the GDT when it is switched to.
 */
#define GDT_TLS_FIRST 6
#define GDT_TLS_COUNT 3

/* Writes a process's TLS descriptors into the GDT (0 = none: all not present). */
void gdt_load_tls(const uint64_t tls[GDT_TLS_COUNT]);

/* Loads the kernel's own GDT (replaces the Stage2 one in low memory). */
void gdt_init(void);
void gdt_get_descriptor(gdtr_t *gdtr);
void gdt_install_tss(void);

#endif