#ifndef ISR_H
#define ISR_H

#include <stdint.h>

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

registers_t *isr_handler(registers_t *r);

/*
 * Arch-neutral access to a trap frame, for code above the arch layer
 * (processes, system calls). Only these know which register is which.
 */
static inline int frame_from_user(const registers_t *f)
{
    return (f->cs & 3) == 3;
}

static inline uintptr_t frame_user_sp(const registers_t *f)
{
    return f->useresp;
}

static inline void frame_set_user_sp(registers_t *f, uintptr_t sp)
{
    f->useresp = (uint32_t)sp;
}

static inline void frame_set_ip(registers_t *f, uintptr_t ip)
{
    f->eip = (uint32_t)ip;
}

/* The value a system call returns (and a new child or thread sees: 0). */
static inline long frame_syscall_result(const registers_t *f)
{
    return (int32_t)f->eax;
}

static inline void frame_set_syscall_result(registers_t *f, long value)
{
    f->eax = (uint32_t)value;
}

/* Starts a new program: at ip with stack sp, every other register cleared. */
static inline void frame_start_user(registers_t *f, uintptr_t ip, uintptr_t sp)
{
    f->edi = f->esi = f->ebp = f->esp = 0;
    f->ebx = f->edx = f->ecx = f->eax = 0;

    f->gs = f->fs = f->es = f->ds = 0x23;
    f->eip = (uint32_t)ip;
    f->useresp = (uint32_t)sp;
    f->eflags = 0x202;
}

/* Back to the system call instruction (int 0x80, 2 bytes) with its number: it runs again. */
static inline void frame_restart_syscall(registers_t *f, uintptr_t nr)
{
    f->eip -= 2;
    f->eax = (uint32_t)nr;
}

#endif