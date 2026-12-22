#include "../../../include/gdt.h"
#include "../../../include/tss.h"
#include "../../../include/isr.h"
#include "../../../include/string.h"

/*
 * The x86-64 GDT:
 *   0x08 kernel code (64-bit)        0x10 kernel data
 *   0x18 user code (32-bit, ia32)    0x20 user data       0x28 user code (64-bit)
 *   0x30~0x40 TLS (set_thread_area, per process, as on i386)
 *   0x48 TSS (a 16-byte descriptor: entries 9 and 10)
 * User code32 / data / code64 are consecutive in the order syscall/sysret
 * expect (ROADMAP 64-3), and the ia32 selectors (0x1B, 0x23, TLS 6~8) are
 * the ones the i386 kernel uses, so 32-bit programs see the same values.
 */
#define TSS_GDT_INDEX 9
#define TSS_SELECTOR  (TSS_GDT_INDEX * 8)
#define GDT_ENTRIES   (TSS_GDT_INDEX + 2)

static gdt_entry_t gdt[GDT_ENTRIES] __attribute__((aligned(8)));
static gdtr_t gdtr;

static void gdt_set_entry(int i, uint32_t base, uint32_t limit,
                          uint8_t access, uint8_t flags)
{
    gdt[i].limit_low   = limit & 0xFFFF;
    gdt[i].base_low    = base & 0xFFFF;
    gdt[i].base_mid    = (base >> 16) & 0xFF;
    gdt[i].access      = access;
    gdt[i].granularity = (flags & 0xF0) | ((limit >> 16) & 0x0F);
    gdt[i].base_high   = (base >> 24) & 0xFF;
}

/* A 64-bit TSS descriptor: the usual 8 bytes, then base[63:32] in the next entry. */
static void gdt_set_tss(int i, uintptr_t base, uint32_t limit)
{
    gdt_set_entry(i, (uint32_t)base, limit, 0x89, 0x00);   /* present, available 64-bit TSS */

    uint32_t high[2] = { (uint32_t)(base >> 32), 0 };
    memcpy(&gdt[i + 1], high, sizeof(high));
}

void gdt_init(void)
{
    gdt_set_entry(0, 0, 0, 0, 0);
    gdt_set_entry(1, 0, 0, 0x9A, 0x20);         /* 0x08 kernel code, L=1 */
    gdt_set_entry(2, 0, 0xFFFFF, 0x92, 0xC0);   /* 0x10 kernel data */
    gdt_set_entry(3, 0, 0xFFFFF, 0xFA, 0xC0);   /* 0x18 user code 32-bit (DPL3) */
    gdt_set_entry(4, 0, 0xFFFFF, 0xF2, 0xC0);   /* 0x20 user data (DPL3) */
    gdt_set_entry(5, 0, 0, 0xFA, 0x20);         /* 0x28 user code 64-bit (DPL3) */
    /* 6~8: TLS (gdt_load_tls) */

    tss_init();
    gdt_set_tss(TSS_GDT_INDEX, (uintptr_t)&tss, sizeof(tss) - 1);

    gdtr.limit = sizeof(gdt) - 1;
    gdtr.base  = (uintptr_t)gdt;

    /* Data segments, then CS through a far return (there is no far jump to an immediate). */
    __asm__ volatile(
        "lgdt %0\n\t"
        "mov %1, %%ax\n\t"
        "mov %%ax, %%ds\n\t"
        "mov %%ax, %%es\n\t"
        "mov %%ax, %%fs\n\t"
        "mov %%ax, %%gs\n\t"
        "mov %%ax, %%ss\n\t"
        "pushq %2\n\t"
        "leaq 1f(%%rip), %%rax\n\t"
        "pushq %%rax\n\t"
        "lretq\n"
        "1:\n\t"
        : : "m"(gdtr), "i"(KERNEL_DS), "i"(KERNEL_CS) : "rax", "memory");

    /* The TSS now, not later: its IST stacks catch a double fault from here on. */
    tss_flush();
}

void gdt_get_descriptor(gdtr_t *out)
{
    __asm__ volatile("sgdt %0" : "=m"(*out));
}

void gdt_load_tls(const uint64_t tls[GDT_TLS_COUNT])
{
    static const uint64_t empty[GDT_TLS_COUNT];

    if (!tls)
        tls = empty;

    /* The CPU reads a descriptor when a selector is loaded: the next pop of %gs picks this up. */
    for (int i = 0; i < GDT_TLS_COUNT; i++)
        memcpy(&gdt[GDT_TLS_FIRST + i], &tls[i], sizeof(gdt_entry_t));
}

/* gdt_init installs and loads the TSS (kernel.c calls these on i386 only). */
void gdt_install_tss(void)
{
}

void tss_flush(void)
{
    __asm__ volatile("ltr %w0" : : "r"(TSS_SELECTOR));
}
