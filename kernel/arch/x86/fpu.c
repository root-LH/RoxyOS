#include "../../include/fpu.h"
#include "../../include/process.h"
#include "../../include/printk.h"
#include "../../include/panic.h"
#include "../../include/string.h"
#include "../../include/cpu.h"

#define CR0_MP  (1u << 1)   /* WAIT/FWAIT also trap on TS */
#define CR0_EM  (1u << 2)   /* emulate: every FPU instruction traps */
#define CR0_TS  (1u << 3)   /* task switched: next FPU use raises #NM */
#define CR0_NE  (1u << 5)   /* x87 errors as #MF instead of IRQ 13 */

#define CR4_OSFXSR     (1u << 9)    /* fxsave/fxrstor and SSE */
#define CR4_OSXMMEXCPT (1u << 10)   /* SSE errors as #XM */

#define CPUID_FXSR (1u << 24)
#define CPUID_SSE  (1u << 25)

#define MXCSR_DEFAULT 0x1F80        /* all SSE exceptions masked */

static int has_fxsr;
static int has_sse;

/* Whose state is in the registers right now (0 = nobody's). */
static struct process *owner;

/* MXCSR bits the CPU accepts (fxrstor of any other raises #GP). */
static uint32_t mxcsr_mask = 0xFFBF;

/* Byte offsets in the fxsave image. */
#define FX_MXCSR      24
#define FX_MXCSR_MASK 28

static uintptr_t read_cr0(void)
{
    uintptr_t v;
    asm volatile("mov %%cr0, %0" : "=r"(v));
    return v;
}

static void write_cr0(uintptr_t v)
{
    asm volatile("mov %0, %%cr0" : : "r"(v) : "memory");
}

static void clts(void)
{
    asm volatile("clts" : : : "memory");
}

static void stts(void)
{
    write_cr0(read_cr0() | CR0_TS);
}

static void save(uint8_t *state)
{
    if (has_fxsr)
    {
#ifdef __x86_64__
        /* 64-bit form: full FPU instruction/data pointers */
        asm volatile("fxsave64 (%0)" : : "r"(state) : "memory");
#else
        asm volatile("fxsave (%0)" : : "r"(state) : "memory");
#endif
    }
    else
    {
        /* fnsave also re-initialises the FPU; nothing needs it afterwards. */
        asm volatile("fnsave (%0)" : : "r"(state) : "memory");
    }
}

static void restore(const uint8_t *state)
{
    if (has_fxsr)
#ifdef __x86_64__
        asm volatile("fxrstor64 (%0)" : : "r"(state) : "memory");
#else
        asm volatile("fxrstor (%0)" : : "r"(state) : "memory");
#endif
    else
        asm volatile("frstor (%0)" : : "r"(state) : "memory");
}

/* A fresh state: x87 control word 0x37F, every exception masked. */
static void reset(void)
{
    asm volatile("fninit");

    if (has_sse)
    {
        uint32_t mxcsr = MXCSR_DEFAULT;
        asm volatile("ldmxcsr %0" : : "m"(mxcsr));
    }
}

void fpu_init(void)
{
    uint32_t eax = 1, ebx, ecx, edx;

    asm volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));

    has_fxsr = (edx & CPUID_FXSR) != 0;
    has_sse = has_fxsr && (edx & CPUID_SSE);

    write_cr0((read_cr0() & ~CR0_EM) | CR0_MP | CR0_NE);

    if (has_fxsr)
    {
        uintptr_t cr4;

        asm volatile("mov %%cr4, %0" : "=r"(cr4));
        cr4 |= CR4_OSFXSR | (has_sse ? CR4_OSXMMEXCPT : 0);
        asm volatile("mov %0, %%cr4" : : "r"(cr4));
    }

    clts();
    reset();

    if (has_fxsr)
    {
        static uint8_t probe[FPU_STATE_SIZE] __attribute__((aligned(16)));
        uint32_t mask;

        memset(probe, 0, sizeof(probe));
        save(probe);
        memcpy(&mask, probe + FX_MXCSR_MASK, sizeof(mask));

        if (mask)
            mxcsr_mask = mask;
    }

    /* Nobody owns it yet: the first user traps and gets a clean state. */
    stts();

    klog("[fpu] x87%s%s, lazy switching\n", has_fxsr ? " + fxsave" : " (fnsave)",
         has_sse ? " + SSE" : "");
}

void fpu_switch_to(process_t *next)
{
    if (next == owner)
        clts();
    else
        stts();
}

void fpu_handle_nm(void)
{
    process_t *proc = process_current();

    if (!proc)
        panic("#NM with no current process");

    uint32_t flags = irq_save();

    clts();

    if (owner != proc)
    {
        if (owner)
            save(owner->fpu_state);

        if (proc->fpu_used)
        {
            restore(proc->fpu_state);
        }
        else
        {
            reset();
            proc->fpu_used = 1;
        }

        owner = proc;
    }

    irq_restore(flags);
}

void fpu_release(process_t *proc)
{
    uint32_t flags = irq_save();

    if (owner == proc)
    {
        owner = 0;

        /* If proc is running, its next FPU use (after exec) starts clean. */
        if (proc == process_current())
            stts();
    }

    proc->fpu_used = 0;

    irq_restore(flags);
}

void fpu_copy(process_t *child, process_t *parent)
{
    uint32_t flags = irq_save();

    child->fpu_used = parent->fpu_used;

    if (parent->fpu_used)
    {
        if (owner == parent)
        {
            /* Live in the registers: save, and keep them loaded for the parent. */
            clts();
            save(parent->fpu_state);

            if (!has_fxsr)
                restore(parent->fpu_state);

            if (parent != process_current())
                stts();
        }

        memcpy(child->fpu_state, parent->fpu_state, FPU_STATE_SIZE);
    }

    irq_restore(flags);
}

/* Brings proc's registers into proc->fpu_state if they are live. Interrupts off. */
static void sync_state(process_t *proc)
{
    if (owner != proc)
        return;

    clts();
    save(proc->fpu_state);

    /* fnsave re-initialised the FPU: the owner keeps using it. */
    if (!has_fxsr)
        restore(proc->fpu_state);

    if (proc != process_current())
        stts();
}

int fpu_get(process_t *proc, uint8_t *out)
{
    uint32_t flags = irq_save();
    int used = proc->fpu_used;

    if (used)
    {
        sync_state(proc);
        memcpy(out, proc->fpu_state, FPU_STATE_SIZE);
    }

    irq_restore(flags);
    return used;
}

void fpu_set(process_t *proc, const uint8_t *state)
{
    uint32_t flags = irq_save();

    memcpy(proc->fpu_state, state, FPU_STATE_SIZE);

    if (has_fxsr)
    {
        /* From user memory: reserved MXCSR bits would make fxrstor fault in the kernel. */
        uint32_t mxcsr;

        memcpy(&mxcsr, proc->fpu_state + FX_MXCSR, sizeof(mxcsr));
        mxcsr &= mxcsr_mask;
        memcpy(proc->fpu_state + FX_MXCSR, &mxcsr, sizeof(mxcsr));
    }

    proc->fpu_used = 1;

    /* The registers hold something else now: load the new state on the next use. */
    if (owner == proc)
    {
        owner = 0;

        if (proc == process_current())
            stts();
    }

    irq_restore(flags);
}
