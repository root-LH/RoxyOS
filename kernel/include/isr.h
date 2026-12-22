#ifndef ISR_H
#define ISR_H

#include "types.h"

/* Selectors, the same in both GDTs (kernel/arch/x86/{i386,x86_64}/gdt.c). */
#define KERNEL_CS   0x08
#define KERNEL_DS   0x10
#define USER32_CS   0x1B    /* i386 / ia32 user code, ring 3 */
#define USER_DS     0x23
#define USER64_CS   0x2B    /* x86-64 user code (x86-64 kernel only) */

/* int_no of frames built by the syscall instruction's entry points (isr.asm). */
#define SYSCALL64_VECTOR 0x100      /* from 64-bit code: the x86-64 ABI */
#define SYSCALL32_VECTOR 0x101      /* from 32-bit code: not supported */

#ifdef __x86_64__

/*
 * The trap frame built by kernel/arch/x86/x86_64/isr.asm: segment
 * selectors and every general register pushed one by one, then the
 * vector, the error code and what the CPU pushed (in long mode always
 * including rsp and ss).
 *
 * The i386 names alias the low 32 bits (eax = rax[31:0], eip, eflags,
 * useresp = rsp): that is the whole register for an ia32 process, so the
 * i386 ABI code (system call arguments, signal frames) reads it as is.
 */
typedef struct registers
{
    uint64_t gs, fs, es, ds;

    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    union { uint64_t rbp; uint32_t ebp; };
    union { uint64_t rdi; uint32_t edi; };
    union { uint64_t rsi; uint32_t esi; };
    union { uint64_t rdx; uint32_t edx; };
    union { uint64_t rcx; uint32_t ecx; };
    union { uint64_t rbx; uint32_t ebx; };
    union { uint64_t rax; uint32_t eax; };

    uint64_t int_no;
    uint64_t err_code;

    union { uint64_t rip; uint32_t eip; };
    uint64_t cs;
    union { uint64_t rflags; uint32_t eflags; };
    union { uint64_t rsp; uint32_t useresp; };
    uint64_t ss;
} registers_t;

_Static_assert(sizeof(registers_t) % 16 == 0, "trap frames keep the stack 16-byte aligned");

#else

typedef struct registers
{
    uint32_t gs, fs, es, ds;

    uint32_t edi, esi, ebp, esp;
    uint32_t ebx, edx, ecx, eax;

    uint32_t int_no;
    uint32_t err_code;

    uint32_t eip;
    uint32_t cs;
    uint32_t eflags;

    uint32_t useresp;
    uint32_t ss;
} registers_t;

#endif

registers_t *isr_handler(registers_t *r);

/*
 * Arch-neutral access to a trap frame, for code above the arch layer
 * (processes, system calls). Only these know which register is which.
 */
static inline int frame_from_user(const registers_t *f)
{
    return (f->cs & 3) == 3;
}

static inline uintptr_t frame_ip(const registers_t *f)
{
#ifdef __x86_64__
    return f->rip;
#else
    return f->eip;
#endif
}

static inline uintptr_t frame_user_sp(const registers_t *f)
{
#ifdef __x86_64__
    return f->rsp;
#else
    return f->useresp;
#endif
}

static inline void frame_set_user_sp(registers_t *f, uintptr_t sp)
{
#ifdef __x86_64__
    f->rsp = sp;
#else
    f->useresp = (uint32_t)sp;
#endif
}

static inline void frame_set_ip(registers_t *f, uintptr_t ip)
{
#ifdef __x86_64__
    f->rip = ip;
#else
    f->eip = (uint32_t)ip;
#endif
}

/* Did this trap come from the syscall instruction (x86-64 ABI)? Else int 0x80 (i386 ABI). */
static inline int frame_native_call(const registers_t *f)
{
#ifdef __x86_64__
    return f->int_no == SYSCALL64_VECTOR;
#else
    (void)f;
    return 0;
#endif
}

/* The value a system call returns (and a new child or thread sees: 0). */
static inline long frame_syscall_result(const registers_t *f)
{
#ifdef __x86_64__
    if (frame_native_call(f))
        return (long)f->rax;
#endif
    return (int32_t)f->eax;
}

static inline void frame_set_syscall_result(registers_t *f, long value)
{
#ifdef __x86_64__
    f->rax = frame_native_call(f) ? (uint64_t)value : (uint32_t)value;   /* ia32: zero-extended eax */
#else
    f->eax = (uint32_t)value;
#endif
}

/*
 * Starts a new program: at ip with stack sp, every other register cleared,
 * in 64-bit mode if native.
 */
static inline void frame_start_user(registers_t *f, uintptr_t ip, uintptr_t sp, int native)
{
#ifdef __x86_64__
    f->r15 = f->r14 = f->r13 = f->r12 = f->r11 = f->r10 = f->r9 = f->r8 = 0;
    f->rdi = f->rsi = f->rbp = 0;
    f->rbx = f->rdx = f->rcx = f->rax = 0;
#else
    f->edi = f->esi = f->ebp = f->esp = 0;
    f->ebx = f->edx = f->ecx = f->eax = 0;
#endif

    f->gs = f->fs = f->es = f->ds = USER_DS;
    f->cs = native ? USER64_CS : USER32_CS;
    f->ss = USER_DS;
    frame_set_ip(f, ip);
    frame_set_user_sp(f, sp);
    f->eflags = 0x202;
}

/*
 * The first frame of a kernel thread: runs entry(void) in ring 0 with
 * interrupts on; when entry returns it returns into exit_fn. f lies at the
 * top of the thread's kernel stack.
 */
static inline void frame_start_kernel(registers_t *f, void (*entry)(void),
                                      void (*exit_fn)(void))
{
    f->gs = f->fs = f->es = f->ds = KERNEL_DS;
    f->cs = KERNEL_CS;
    f->eflags = 0x202;

#ifdef __x86_64__
    /*
     * iretq always pops rsp and ss: the thread's stack starts just below
     * its first frame, holding the return address of entry (rsp % 16 == 8
     * at a function's first instruction, as after a call).
     */
    uintptr_t *sp = (uintptr_t *)f - 1;

    *sp = (uintptr_t)exit_fn;
    f->rip = (uintptr_t)entry;
    f->rsp = (uintptr_t)sp;
    f->ss = KERNEL_DS;
#else
    /*
     * A ring 0 -> ring 0 iret does not pop useresp/ss, so after the first
     * iret ESP points at the useresp slot. Storing the exit trampoline
     * there makes it the return address of entry().
     */
    f->eip = (uint32_t)entry;
    f->useresp = (uint32_t)exit_fn;
#endif
}

/* Back to the system call instruction (int 0x80 or syscall, both 2 bytes) with its number: it runs again. */
static inline void frame_restart_syscall(registers_t *f, uintptr_t nr)
{
#ifdef __x86_64__
    f->rip -= 2;
    f->rax = nr;
#else
    f->eip -= 2;
    f->eax = (uint32_t)nr;
#endif
}

#endif
