/*
 * The x86-64 kernel, ROADMAP 64-0: boot into long mode and get serial output,
 * kprintf and panic working. boot/stage2.asm has already switched to long mode
 * and left its page tables, GDT and the E820 map in low memory; there is no
 * IDT yet, so any exception resets the machine (64-1 adds the IDT, the kernel's
 * own page tables and the rest of the kernel).
 */

#include "../../include/types.h"
#include "../../include/printk.h"
#include "../../include/serial.h"
#include "../../include/vga.h"
#include "../../include/panic.h"
#include "../../include/memory.h"
#include "../../include/paging.h"

#define MSR_EFER    0xC0000080
#define EFER_LME    (1u << 8)
#define EFER_LMA    (1u << 10)

extern uint8_t _kernel_start[];
extern uint8_t _kernel_end[];

static uint64_t rdmsr(uint32_t msr)
{
    uint32_t lo, hi;
    asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}

static void cpuid(uint32_t leaf, uint32_t regs[4])
{
    asm volatile("cpuid"
                 : "=a"(regs[0]), "=b"(regs[1]), "=c"(regs[2]), "=d"(regs[3])
                 : "a"(leaf), "c"(0));
}

static uintptr_t read_cr(int n)
{
    uintptr_t v = 0;

    if (n == 0)
        asm volatile("mov %%cr0, %0" : "=r"(v));
    else if (n == 3)
        asm volatile("mov %%cr3, %0" : "=r"(v));
    else if (n == 4)
        asm volatile("mov %%cr4, %0" : "=r"(v));

    return v;
}

static void print_cpu(void)
{
    uint32_t r[4];
    char vendor[13];

    cpuid(0, r);
    *(uint32_t *)&vendor[0] = r[1];
    *(uint32_t *)&vendor[4] = r[3];
    *(uint32_t *)&vendor[8] = r[2];
    vendor[12] = '\0';

    char brand[49] = "";

    cpuid(0x80000000, r);
    if (r[0] >= 0x80000004)
    {
        for (uint32_t i = 0; i < 3; i++)
            cpuid(0x80000002 + i, (uint32_t *)&brand[i * 16]);
        brand[48] = '\0';
    }

    const char *b = brand;
    while (*b == ' ')
        b++;

    kprintf("cpu: %s %s\n", vendor, b);
}

static void print_mode(void)
{
    uint64_t efer = rdmsr(MSR_EFER);

    kprintf("mode: EFER=%lx (LME %d, LMA %d) CR0=%lx CR3=%lx CR4=%lx\n",
            (unsigned long)efer, !!(efer & EFER_LME), !!(efer & EFER_LMA),
            read_cr(0), read_cr(3), read_cr(4));

    if (!(efer & EFER_LMA))
        panic("long mode is not active");
}

/* Stage2 left the E820 map at physical 0x9000 (read through the direct map). */
static void print_memory_map(void)
{
    uint16_t count = *(volatile uint16_t *)P2V(E820_COUNT_ADDR);
    const struct e820_entry *map = (const struct e820_entry *)P2V(E820_MAP_ADDR);
    uint64_t usable = 0;

    if (count > E820_MAX_ENTRIES)
        count = E820_MAX_ENTRIES;

    kprintf("memory map (E820, %u entries):\n", count);

    for (uint32_t i = 0; i < count; i++)
    {
        uint64_t base = map[i].base_addr;
        uint64_t len = map[i].length;

        kprintf("  %016llx-%016llx type %u\n",
                (unsigned long long)base, (unsigned long long)(base + len - 1), map[i].type);

        if (map[i].type == E820_USABLE)
            usable += len;
    }

    kprintf("usable: %llu bytes (%llu MB)\n",
            (unsigned long long)usable, (unsigned long long)(usable >> 20));
}

void kernel_main64(void)
{
    vga_clear();

    if (serial_init() == 0)
        klog("\n[boot] RoxyOS x86-64 serial log on COM1\n");

    kprintf("RoxyOS x86-64 kernel (long mode)\n");
    kprintf("kernel: %p-%p, physical %lx-%lx\n",
            (void *)_kernel_start, (void *)_kernel_end,
            V2P(_kernel_start), V2P(_kernel_end));

    print_cpu();
    print_mode();
    print_memory_map();

    panic("x86-64 kernel: nothing more to run yet (ROADMAP 64-1)");
}
