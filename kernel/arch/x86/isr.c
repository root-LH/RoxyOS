#include "../../include/panic.h"
#include "../../include/isr.h"
#include "../../include/printk.h"
#include "../../include/process.h"
#include "../../include/scheduler.h"
#include "../../include/vm.h"

#define EXC_DEVICE_NOT_AVAILABLE 7
#define EXC_PAGE_FAULT 14

/* Page fault error code bits */
#define PF_PRESENT  0x01  /* 0: non-present page, 1: protection violation */
#define PF_WRITE    0x02  /* 0: read, 1: write                            */
#define PF_USER     0x04  /* 0: supervisor, 1: user mode                  */
#define PF_RSVD     0x08  /* reserved bit set in a paging entry           */
#define PF_IFETCH   0x10  /* instruction fetch                            */

static const char *exception_messages[32] =
{
    "Division By Zero",
    "Debug",
    "Non Maskable Interrupt",
    "Breakpoint",
    "Overflow",
    "Bound Range Exceeded",
    "Invalid Opcode",
    "Device Not Available",

    "Double Fault",
    "Coprocessor Segment Overrun",

    "Invalid TSS",
    "Segment Not Present",
    "Stack Fault",
    "General Protection Fault",
    "Page Fault",

    "Reserved",

    "x87 Floating Point",
    "Alignment Check",
    "Machine Check",
    "SIMD Floating Point",

    "Virtualization",
    "Control Protection",
    "Reserved",
    "Reserved",
    "Reserved",
    "Reserved",
    "Reserved",
    "Reserved",
    "Hypervisor Injection",
    "VMM Communication",
    "Security Exception",
    "Reserved"
};

static uintptr_t read_cr2(void)
{
    uintptr_t v;
    asm volatile("mov %%cr2, %0" : "=r"(v));
    return v;
}

static int from_user_mode(registers_t *r)
{
    return (r->cs & 3) == 3;
}

/* The signal a fault in user mode stands for, as Linux sends it. */
static int fault_signal(uint32_t int_no)
{
    switch (int_no)
    {
        case 0:  return SIGFPE;     /* divide error */
        case 1:
        case 3:  return SIGTRAP;    /* debug, breakpoint */
        case 6:  return SIGILL;     /* invalid opcode */
        case 16:
        case 19: return SIGFPE;     /* x87, SIMD floating point */
        case 17: return SIGBUS;     /* alignment check */
        default: return SIGSEGV;    /* page fault, general protection, ... */
    }
}

/* si_code for the signal of exception int_no. */
static int fault_code(uint32_t int_no)
{
    switch (int_no)
    {
        case 0:  return FPE_INTDIV;
        case 3:  return TRAP_BRKPT;
        case 6:  return ILL_ILLOPN;
        case 16:
        case 19: return FPE_FLTINV;
        case 17: return BUS_ADRALN;
        default: return SI_KERNEL;
    }
}

/* Whether proc has a handler for sig that it does not block (the fault is then not reported). */
static int catches(process_t *proc, int sig)
{
    uaddr_t handler = G(proc)->sig_actions[sig].handler;

    return handler != HANDLER_DFL && handler != HANDLER_IGN &&
           !(proc->sig_mask & SIGBIT(sig));
}

/*
 * A fault of the current user process: signal sig goes to its handler
 * (the frame is resumed and signal_deliver calls the handler), or the
 * process ends as sig would and the next process's frame is returned.
 */
static registers_t *user_fault(registers_t *r, int sig, int code, uaddr_t addr)
{
    process_t *proc = process_current();

    process_fault_signal(proc, sig, code, addr);

    if (proc->state != PROCESS_EXITED)
        return r;

    kprintf("[fault] pid %u killed\n", proc->pid);

    registers_t *next = process_reschedule_from_trap(r);
    scheduler_clear_resched();

    return next;
}

/*
 * The faulting page is there now. Waiting for the disk took time: a
 * process that was killed or told to stop meanwhile does so first.
 */
static registers_t *fault_done(process_t *proc, registers_t *r)
{
    proc->trapframe = r;

    if (!proc->killed && !proc->sig_stop)
        return r;

    process_syscall_exit(proc, r, 0, 0);

    registers_t *next = process_reschedule_from_trap(r);
    scheduler_clear_resched();

    return next;
}

static registers_t *page_fault_handler(registers_t *r)
{
    uaddr_t addr = read_cr2();
    uint32_t err = (uint32_t)r->err_code;

    const char *cause  = (err & PF_PRESENT) ? "protection violation" : "page not present";
    const char *access = (err & PF_IFETCH) ? "exec" : (err & PF_WRITE) ? "write" : "read";
    const char *mode   = (err & PF_USER) ? "user" : "kernel";

    process_t *proc = process_current();

    if (from_user_mode(r) && proc && proc->type == PROCESS_USER)
    {
        int sig = SIGSEGV, code = SEGV_MAPERR;

        proc->trapframe = r;

        int why = (err & PF_RSVD) ? -EFAULT :
                  vm_fault(proc->page_directory, addr,
                           (err & PF_IFETCH) ? PROT_EXEC : (err & PF_WRITE) ? PROT_WRITE : PROT_READ);

        if (why == 0 || proc->killed)
            return fault_done(proc, r);

        switch (why)
        {
            case -EACCES: code = SEGV_ACCERR; break;
            case -ENXIO:
            case -EIO:    sig = SIGBUS; code = BUS_ADRERR; break;
            case -ENOMEM: sig = SIGKILL; code = SI_KERNEL; break;
        }

        if (sig == SIGKILL)
            kprintf("\n[page fault] pid %u: out of memory\n", proc->pid);
        else if (!catches(proc, sig))
            kprintf("\n[page fault] pid %u: %s %s at %p (%s%s), eip=%p\n",
                    proc->pid, mode, access, (void *)addr, cause,
                    (err & PF_RSVD) ? ", reserved bit" : "",
                    (void *)frame_ip(r));

        return user_fault(r, sig, code, addr);
    }

    panic_regs(r, "Page Fault: %s %s at %p (%s%s)\npid=%u",
               mode, access, (void *)addr, cause,
               (err & PF_RSVD) ? ", reserved bit" : "",
               proc ? proc->pid : 0);
}

registers_t *isr_handler(registers_t *r)
{
    if (r->int_no == EXC_PAGE_FAULT)
        return page_fault_handler(r);

    /* First FPU/SSE instruction since a switch (CR0.TS): load its registers. */
    if (r->int_no == EXC_DEVICE_NOT_AVAILABLE)
    {
        fpu_handle_nm();
        return r;
    }

    uint32_t int_no = (uint32_t)r->int_no;
    const char *name = int_no < 32 ? exception_messages[int_no] : "Unknown";
    process_t *proc = process_current();

    /* Any other CPU exception raised by a user process kills only that process. */
    if (from_user_mode(r) && proc && proc->type == PROCESS_USER)
    {
        int sig = fault_signal(int_no);

        if (!catches(proc, sig))
            kprintf("\n[exception] pid %u: %s (err=%08x) at eip=%p\n",
                    proc->pid, name, (uint32_t)r->err_code, (void *)frame_ip(r));

        return user_fault(r, sig, fault_code(int_no),
                          sig == SIGSEGV ? 0 : frame_ip(r));
    }

    panic_regs(r, "%s", name);
}
