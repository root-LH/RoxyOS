#include "../../../include/gdt.h"
#include "../../../include/isr.h"
#include "../../../include/printk.h"

/*
 * The `syscall` instruction (x86-64 programs) and the FS/GS bases (their
 * TLS). The entry points are in isr.asm.
 */
#define MSR_EFER    0xC0000080
#define MSR_STAR    0xC0000081
#define MSR_LSTAR   0xC0000082
#define MSR_CSTAR   0xC0000083
#define MSR_FMASK   0xC0000084
#define MSR_FS_BASE 0xC0000100
#define MSR_GS_BASE 0xC0000101

#define EFER_SCE 0x1

/* Cleared on entry: TF, IF, DF, IOPL, NT (iretq would fault on it), AC. */
#define SYSCALL_FMASK (0x100 | 0x200 | 0x400 | 0x3000 | 0x4000 | 0x40000)

extern void syscall64_entry(void);
extern void syscall32_entry(void);

static uint64_t rdmsr(uint32_t msr)
{
    uint32_t lo, hi;

    asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));

    return ((uint64_t)hi << 32) | lo;
}

static void wrmsr(uint32_t msr, uint64_t value)
{
    asm volatile("wrmsr" : : "c"(msr), "a"((uint32_t)value), "d"((uint32_t)(value >> 32)));
}

void syscall_init(void)
{
    /*
     * syscall loads CS = STAR[47:32] and SS = that + 8; sysretq loads
     * CS = STAR[63:48] + 16 (user code 64) and SS = STAR[63:48] + 8 (user
     * data), which is why the GDT has code32, data, code64 in that order.
     */
    wrmsr(MSR_STAR, ((uint64_t)USER32_CS << 48) | ((uint64_t)KERNEL_CS << 32));
    wrmsr(MSR_LSTAR, (uintptr_t)syscall64_entry);

    /* From 32-bit code (AMD and QEMU; Intel raises #UD): must lead somewhere, it is refused. */
    wrmsr(MSR_CSTAR, (uintptr_t)syscall32_entry);
    wrmsr(MSR_FMASK, SYSCALL_FMASK);
    wrmsr(MSR_EFER, rdmsr(MSR_EFER) | EFER_SCE);

    klog("[cpu] syscall/sysret enabled\n");
}

void fsgs_load_bases(uint64_t fs_base, uint64_t gs_base)
{
    /* Null selectors first: loading one may clear the base. The kernel itself uses neither. */
    asm volatile("mov %w0, %%fs\n\tmov %w0, %%gs" : : "r"(0));
    wrmsr(MSR_FS_BASE, fs_base);
    wrmsr(MSR_GS_BASE, gs_base);
}
