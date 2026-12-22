#include "include/signal.h"
#include "include/process.h"
#include "include/paging.h"
#include "include/vm.h"
#include "include/scheduler.h"
#include "include/string.h"
#include "include/cpu.h"
#include "include/fpu.h"
#include "include/gdt.h"
#include "include/printk.h"

/*
 * Signal delivery (ROADMAP 9A-2 / 10 L3): Linux i386 signal frames on the
 * user stack, and sigreturn / rt_sigreturn to come back from a handler.
 *
 * Frame without SA_SIGINFO, at the handler's esp:
 *     pretcode  sig  sigcontext  extramask  retcode[8]
 * The handler returns into pretcode (sa_restorer, or retcode: pop %eax;
 * mov $119,%eax; int $0x80), so sigreturn finds the frame at esp - 8.
 *
 * With SA_SIGINFO:
 *     pretcode  sig  &info  &uc  siginfo_t  ucontext  retcode[8]
 * (retcode: mov $173,%eax; int $0x80), found by rt_sigreturn at esp - 4.
 *
 * An FPU state image (if the process used the FPU), 16-byte aligned, goes
 * above the frame; sigcontext.fpstate points at it.
 *
 * An x86-64 process always gets the rt frame of its own ABI, whether or not
 * SA_SIGINFO is set, at the handler's rsp:
 *     pretcode  ucontext  siginfo_t
 * with the handler's arguments in rdi, rsi, rdx. It starts below the 128
 * bytes under rsp that the interrupted code may be using (the red zone),
 * and pretcode must be sa_restorer: there is no trampoline.
 */

struct sigframe
{
    uint32_t pretcode;
    int32_t sig;
    struct sigcontext sc;
    uint32_t extramask;             /* blocked signals 33~64 before the handler */
    uint8_t retcode[8];
};

struct rt_sigframe
{
    uint32_t pretcode;
    int32_t sig;
    uint32_t pinfo;
    uint32_t puc;
    siginfo_t info;
    struct ucontext_k uc;
    uint8_t retcode[8];
};

struct rt_sigframe_n64
{
    uint64_t pretcode;
    struct ucontext_n64 uc;
    struct siginfo_n64 info;
};

_Static_assert(sizeof(struct rt_sigframe_n64) == 440, "the frame must match Linux x86-64");
_Static_assert(sizeof(siginfo_t) == 128, "siginfo_t must match Linux");
_Static_assert(sizeof(struct sigcontext) == 88, "struct sigcontext must match Linux i386");

#define EFLAGS_TF 0x00100
#define EFLAGS_DF 0x00400
#define EFLAGS_RF 0x10000

/* Flags a handler may change through sigcontext: CF PF AF ZF SF TF DF OF AC RF. */
#define EFLAGS_USER 0x50DD5

/* SIGKILL and SIGSTOP are never blocked. */
static void set_mask(process_t *proc, ksigset_t mask)
{
    proc->sig_mask = mask & ~(SIGBIT(SIGKILL) | SIGBIT(SIGSTOP));
}

/* Is sp on proc's sigaltstack? */
static int on_altstack(const process_t *proc, uaddr_t sp)
{
    return proc->ss_size && sp - proc->ss_sp - 1 < proc->ss_size;  /* (ss_sp, ss_sp + size] */
}

void signal_get_altstack(const process_t *proc, uaddr_t sp, altstack_t *out)
{
    out->sp = proc->ss_sp;
    out->size = proc->ss_size;
    out->flags = !proc->ss_size ? SS_DISABLE
               : (on_altstack(proc, sp) ? SS_ONSTACK : 0) | proc->ss_flags;
}

int signal_set_altstack(process_t *proc, uaddr_t sp, const altstack_t *ss)
{
    uint32_t mode = ss->flags & ~SS_AUTODISARM;

    if (on_altstack(proc, sp))
        return -EPERM;

    if (mode != 0 && mode != SS_ONSTACK && mode != SS_DISABLE)
        return -EINVAL;

    if (mode == SS_DISABLE)
    {
        proc->ss_sp = proc->ss_size = proc->ss_flags = 0;
        return 0;
    }

    if (ss->size < MINSIGSTKSZ)
        return -ENOMEM;

    proc->ss_sp = ss->sp;
    proc->ss_size = ss->size;
    proc->ss_flags = ss->flags & SS_AUTODISARM;

    return 0;
}

static void save_context(struct sigcontext *sc, const registers_t *f, uint32_t fpstate,
                         uint32_t oldmask, const sig_source_t *src)
{
    memset(sc, 0, sizeof(*sc));
    sc->gs = f->gs & 0xFFFF;
    sc->fs = f->fs & 0xFFFF;
    sc->es = f->es & 0xFFFF;
    sc->ds = f->ds & 0xFFFF;
    sc->edi = f->edi;
    sc->esi = f->esi;
    sc->ebp = f->ebp;
    sc->esp = f->useresp;
    sc->ebx = f->ebx;
    sc->edx = f->edx;
    sc->ecx = f->ecx;
    sc->eax = f->eax;
    sc->trapno = f->int_no;
    sc->err = f->err_code;
    sc->eip = f->eip;
    sc->cs = f->cs & 0xFFFF;
    sc->eflags = f->eflags;
    sc->esp_at_signal = f->useresp;
    sc->ss = f->ss & 0xFFFF;
    sc->fpstate = fpstate;
    sc->oldmask = oldmask;
    sc->cr2 = src->addr;
}

/* The mask a handler returns to: after sigsuspend, the one from before it. */
static ksigset_t mask_to_restore(const process_t *proc)
{
    return proc->sig_restore_mask ? proc->sig_saved_mask : proc->sig_mask;
}

/* The i386 frame; f enters the handler. Returns 0, or -1 if the stack cannot take it. */
static int setup_frame_ia32(process_t *proc, registers_t *f, int sig,
                            const sigact_t *act, const sig_source_t *src)
{
    pte_t *pd = proc->page_directory;
    uint32_t sp = frame_user_sp(f);     /* an i386 frame: 32-bit addresses */
    uint32_t fpstate = 0;
    uint8_t fpu[FPU_STATE_SIZE];
    altstack_t altstack;
    ksigset_t old = mask_to_restore(proc);
    uint32_t old_lo = (uint32_t)old, old_hi = (uint32_t)(old >> 32);

    /* Saved for the handler's rt_sigreturn before the stack is switched (or disarmed). */
    signal_get_altstack(proc, sp, &altstack);

    if ((act->flags & SA_ONSTACK) && proc->ss_size && !on_altstack(proc, sp))
        sp = proc->ss_sp + proc->ss_size;

    if (fpu_get(proc, fpu))
    {
        sp = (sp - FPU_STATE_SIZE) & ~15u;

        if (copy_to_user(pd, sp, fpu, FPU_STATE_SIZE) != 0)
            return -1;

        fpstate = sp;
    }

    uint32_t restorer = (act->flags & SA_RESTORER) ? (uint32_t)act->restorer : 0;
    uint32_t sigpage = (uint32_t)vm_of(pd)->sigpage;

    if (act->flags & SA_SIGINFO)
    {
        struct rt_sigframe fr;

        /* As after a call: esp + 4 is 16-byte aligned at the handler's first instruction. */
        sp = ((sp - sizeof(fr) + 4) & ~15u) - 4;

        memset(&fr, 0, sizeof(fr));
        fr.sig = sig;
        fr.pinfo = sp + __builtin_offsetof(struct rt_sigframe, info);
        fr.puc = sp + __builtin_offsetof(struct rt_sigframe, uc);
        fr.pretcode = restorer ? restorer : sigpage + SIGPAGE_RT_SIGRETURN;
        process_fill_siginfo((user_siginfo_t *)&fr.info, 0, sig, src);
        fr.uc.uc_stack.ss_sp = (__abi_uptr)altstack.sp;
        fr.uc.uc_stack.ss_flags = (int)altstack.flags;
        fr.uc.uc_stack.ss_size = altstack.size;
        save_context(&fr.uc.uc_mcontext, f, fpstate, old_lo, src);
        fr.uc.uc_sigmask[0] = old_lo;
        fr.uc.uc_sigmask[1] = old_hi;

        /* As Linux: not run (the stack is not executable), but debuggers know a frame by it. */
        static const uint8_t code[8] = { 0xB8, SYS_RT_SIGRETURN, 0, 0, 0, 0xCD, 0x80, 0 };
        memcpy(fr.retcode, code, sizeof(code));

        if (copy_to_user(pd, sp, &fr, sizeof(fr)) != 0)
            return -1;

        /* As Linux: only an rt frame disarms, since only rt_sigreturn puts it back. */
        if (proc->ss_flags & SS_AUTODISARM)
            proc->ss_sp = proc->ss_size = proc->ss_flags = 0;

        f->eax = (uint32_t)sig;
        f->edx = fr.pinfo;
        f->ecx = fr.puc;
    }
    else
    {
        struct sigframe fr;

        sp = ((sp - sizeof(fr) + 4) & ~15u) - 4;

        memset(&fr, 0, sizeof(fr));
        fr.sig = sig;
        fr.pretcode = restorer ? restorer : sigpage + SIGPAGE_SIGRETURN;
        save_context(&fr.sc, f, fpstate, old_lo, src);
        fr.extramask = old_hi;

        static const uint8_t code[8] = { 0x58, 0xB8, SYS_SIGRETURN, 0, 0, 0, 0xCD, 0x80 };
        memcpy(fr.retcode, code, sizeof(code));

        if (copy_to_user(pd, sp, &fr, sizeof(fr)) != 0)
            return -1;

        f->eax = (uint32_t)sig;
        f->edx = 0;
        f->ecx = 0;
    }

    frame_set_user_sp(f, sp);
    frame_set_ip(f, (uint32_t)act->handler);     /* ia32: a 32-bit address */
    f->cs = USER32_CS;
    f->ss = f->ds = f->es = USER_DS;

    return 0;
}

#ifdef __x86_64__

/* The x86-64 frame; f enters the handler. Returns 0, or -1 if it cannot be built. */
static int setup_frame_native(process_t *proc, registers_t *f, int sig,
                              const sigact_t *act, const sig_source_t *src)
{
    pte_t *pd = proc->page_directory;
    uaddr_t end = vmm_layout(pd)->end;
    struct rt_sigframe_n64 fr;
    uint8_t fpu[FPU_STATE_SIZE];
    altstack_t altstack;

    /* No restorer: nothing to return to (as Linux). A non-canonical rip would fault in iretq. */
    if (!(act->flags & SA_RESTORER) || act->handler >= end)
        return -1;

    memset(&fr, 0, sizeof(fr));
    signal_get_altstack(proc, f->rsp, &altstack);

    uaddr_t sp = f->rsp - 128;      /* the red zone */

    if ((act->flags & SA_ONSTACK) && proc->ss_size && !on_altstack(proc, f->rsp))
        sp = proc->ss_sp + proc->ss_size;

    if (fpu_get(proc, fpu))
    {
        sp = (sp - FPU_STATE_SIZE) & ~(uaddr_t)15;

        if (copy_to_user(pd, sp, fpu, FPU_STATE_SIZE) != 0)
            return -1;

        fr.uc.uc_mcontext.fpstate = sp;
    }

    /* As after a call: rsp + 8 is 16-byte aligned at the handler's first instruction. */
    sp = ((sp - sizeof(fr)) & ~(uaddr_t)15) - 8;

    fr.pretcode = act->restorer;
    fr.uc.uc_stack.ss_sp = altstack.sp;
    fr.uc.uc_stack.ss_flags = (int32_t)altstack.flags;
    fr.uc.uc_stack.ss_size = altstack.size;
    fr.uc.uc_sigmask = mask_to_restore(proc);
    process_fill_siginfo((user_siginfo_t *)&fr.info, 1, sig, src);

    struct sigcontext_n64 *sc = &fr.uc.uc_mcontext;

    sc->r8 = f->r8;
    sc->r9 = f->r9;
    sc->r10 = f->r10;
    sc->r11 = f->r11;
    sc->r12 = f->r12;
    sc->r13 = f->r13;
    sc->r14 = f->r14;
    sc->r15 = f->r15;
    sc->rdi = f->rdi;
    sc->rsi = f->rsi;
    sc->rbp = f->rbp;
    sc->rbx = f->rbx;
    sc->rdx = f->rdx;
    sc->rax = f->rax;
    sc->rcx = f->rcx;
    sc->rsp = f->rsp;
    sc->rip = f->rip;
    sc->rflags = f->rflags;
    sc->cs = (uint16_t)f->cs;
    sc->ss = (uint16_t)f->ss;
    sc->trapno = f->int_no < 32 ? f->int_no : 0;
    sc->err = f->err_code;
    sc->oldmask = fr.uc.uc_sigmask;
    sc->cr2 = src->addr;

    if (copy_to_user(pd, sp, &fr, sizeof(fr)) != 0)
        return -1;

    if (proc->ss_flags & SS_AUTODISARM)
        proc->ss_sp = proc->ss_size = proc->ss_flags = 0;

    f->rdi = (uint32_t)sig;
    f->rsi = sp + __builtin_offsetof(struct rt_sigframe_n64, info);
    f->rdx = sp + __builtin_offsetof(struct rt_sigframe_n64, uc);
    f->rax = 0;                     /* a variadic handler: no vector arguments */
    f->rsp = sp;
    f->rip = act->handler;
    f->cs = USER64_CS;
    f->ss = USER_DS;

    return 0;
}

#endif

/*
 * Pushes the frame for sig on proc's user stack and points frame f at the
 * handler. Returns 0, or -1 if the stack cannot take it.
 */
static int setup_frame(process_t *proc, registers_t *f, int sig,
                       const sigact_t *act, const sig_source_t *src)
{
    ksigset_t old = mask_to_restore(proc);
    int err;

#ifdef __x86_64__
    if (process_is_native(proc))
        err = setup_frame_native(proc, f, sig, act, src);
    else
#endif
        err = setup_frame_ia32(proc, f, sig, act, src);

    if (err != 0)
        return -1;

    f->eflags &= ~(EFLAGS_TF | EFLAGS_DF | EFLAGS_RF);

    /* The handler runs with sa_mask, and its own signal unless SA_NODEFER. */
    proc->sig_restore_mask = 0;
    set_mask(proc, old | act->mask |
                   ((act->flags & SA_NODEFER) ? 0 : SIGBIT(sig)));

    if (act->flags & SA_RESETHAND)
        memset(&G(proc)->sig_actions[sig], 0, sizeof(G(proc)->sig_actions[sig]));

    /* A clean FPU for the handler; sigreturn brings the saved one back. */
    fpu_release(proc);

    return 0;
}

/* A frame that cannot be built or read back: SIGSEGV that cannot be caught. */
static void force_segv(process_t *proc)
{
    klog("[signal] pid %u: bad signal frame, killed\n", proc->pid);

    memset(&G(proc)->sig_actions[SIGSEGV], 0, sizeof(G(proc)->sig_actions[SIGSEGV]));
    process_fault_signal(proc, SIGSEGV, SI_KERNEL, 0);
}

registers_t *signal_deliver(registers_t *frame)
{
    process_t *proc = process_current();

    if (!proc || proc->type != PROCESS_USER || !frame_from_user(frame) ||
        proc->state == PROCESS_EXITED)
        return frame;

    uint32_t flags = irq_save();

    proc->trapframe = frame;

    while (!proc->killed && !proc->stopped && proc->state != PROCESS_EXITED)
    {
        int sig = process_next_signal(proc);

        if (!sig)
            break;

        sig_source_t src = process_take_signal(proc, sig);
        sigact_t act = G(proc)->sig_actions[sig];

        if (act.handler == HANDLER_IGN)
            continue;

        if (act.handler == HANDLER_DFL)
        {
            process_default_signal(proc, sig);
            continue;
        }

        if (setup_frame(proc, frame, sig, &act, &src) != 0)
            force_segv(proc);

        /* One handler per return to user mode; the next one comes at the next. */
        break;
    }

    /* sigsuspend without a handler run (the process ends or stops): put the mask back. */
    if (proc->sig_restore_mask)
    {
        proc->sig_restore_mask = 0;
        set_mask(proc, proc->sig_saved_mask);
    }

    /* Building the frame may have slept (vm_fault): killed or told to stop meanwhile. */
    if (proc->killed || proc->sig_stop)
    {
        proc->trapframe = frame;
        process_syscall_exit(proc, frame, 0, 0);
    }

    /* Stopped or ended just now: run someone else. */
    if (scheduler_need_resched() && (proc->state == PROCESS_EXITED || proc->stopped))
    {
        frame = process_reschedule_from_trap(frame);
        scheduler_clear_resched();
    }

    irq_restore(flags);

    return frame;
}

/* A selector sigreturn may load: none, the user data segment, or a TLS entry. */
static int user_selector_ok(uint32_t sel)
{
    sel &= 0xFFFF;

    if (sel == 0)
        return 1;

    if ((sel & 7) != 3)
        return 0;

    uint32_t index = sel >> 3;

    return sel == USER_DS || (index >= GDT_TLS_FIRST && index < GDT_TLS_FIRST + GDT_TLS_COUNT);
}

/* Puts back the registers and FPU of sc. Returns 0, or -1 if sc is not acceptable. */
static int restore_context(process_t *proc, registers_t *f, const struct sigcontext *sc)
{
    if (!user_selector_ok(sc->gs) || !user_selector_ok(sc->fs) ||
        !user_selector_ok(sc->es) || !user_selector_ok(sc->ds))
        return -1;

    if (sc->fpstate)
    {
        uint8_t fpu[FPU_STATE_SIZE];

        if (copy_from_user(proc->page_directory, fpu, sc->fpstate, FPU_STATE_SIZE) != 0)
            return -1;

        fpu_set(proc, fpu);
    }
    else
    {
        fpu_release(proc);
    }

    f->gs = sc->gs & 0xFFFF;
    f->fs = sc->fs & 0xFFFF;
    f->es = sc->es & 0xFFFF;
    f->ds = sc->ds & 0xFFFF;
    f->edi = sc->edi;
    f->esi = sc->esi;
    f->ebp = sc->ebp;
    f->ebx = sc->ebx;
    f->edx = sc->edx;
    f->ecx = sc->ecx;
    f->eax = sc->eax;
    f->eip = sc->eip;
    f->useresp = sc->esp;
    f->eflags = (f->eflags & ~EFLAGS_USER) | (sc->eflags & EFLAGS_USER);
    f->cs = USER32_CS;
    f->ss = USER_DS;

    return 0;
}

#ifdef __x86_64__

/* rt_sigreturn of an x86-64 process: the restorer's ret popped pretcode. 0, or -1 if bad. */
static int sigreturn_native(process_t *proc, registers_t *f)
{
    struct rt_sigframe_n64 fr;
    const struct sigcontext_n64 *sc = &fr.uc.uc_mcontext;

    if (copy_from_user(proc->page_directory, &fr, f->rsp - 8, sizeof(fr)) != 0)
        return -1;

    /* iretq to a non-canonical address would fault in the kernel. */
    if (sc->rip >= vmm_layout(proc->page_directory)->end)
        return -1;

    if (sc->fpstate)
    {
        uint8_t fpu[FPU_STATE_SIZE];

        if (copy_from_user(proc->page_directory, fpu, sc->fpstate, FPU_STATE_SIZE) != 0)
            return -1;

        fpu_set(proc, fpu);
    }
    else
    {
        fpu_release(proc);
    }

    f->r8 = sc->r8;
    f->r9 = sc->r9;
    f->r10 = sc->r10;
    f->r11 = sc->r11;
    f->r12 = sc->r12;
    f->r13 = sc->r13;
    f->r14 = sc->r14;
    f->r15 = sc->r15;
    f->rdi = sc->rdi;
    f->rsi = sc->rsi;
    f->rbp = sc->rbp;
    f->rbx = sc->rbx;
    f->rdx = sc->rdx;
    f->rax = sc->rax;
    f->rcx = sc->rcx;
    f->rsp = sc->rsp;
    f->rip = sc->rip;
    f->eflags = (f->eflags & ~EFLAGS_USER) | ((uint32_t)sc->rflags & EFLAGS_USER);
    f->cs = USER64_CS;
    f->ss = USER_DS;

    set_mask(proc, fr.uc.uc_sigmask);

    altstack_t ss = { fr.uc.uc_stack.ss_sp, (uint32_t)fr.uc.uc_stack.ss_flags,
                      fr.uc.uc_stack.ss_size };

    signal_set_altstack(proc, f->rsp, &ss);

    return 0;
}

#endif

long signal_sigreturn(registers_t *f, int rt)
{
    process_t *proc = process_current();

    if (!proc || proc->type != PROCESS_USER)
        return -EPERM;

#ifdef __x86_64__
    if (process_is_native(proc))
    {
        if (sigreturn_native(proc, f) == 0)
            return (long)f->rax;

        force_segv(proc);
        return 0;
    }
#endif

    int bad;

    if (rt)
    {
        struct rt_sigframe fr;

        bad = copy_from_user(proc->page_directory, &fr, f->useresp - 4, sizeof(fr)) != 0 ||
              restore_context(proc, f, &fr.uc.uc_mcontext) != 0;

        if (!bad)
        {
            set_mask(proc, fr.uc.uc_sigmask[0] | ((ksigset_t)fr.uc.uc_sigmask[1] << 32));

            /* The sigaltstack as it was (Linux restore_altstack; errors are ignored). */
            altstack_t ss = { (uaddr_t)fr.uc.uc_stack.ss_sp, (uint32_t)fr.uc.uc_stack.ss_flags,
                              fr.uc.uc_stack.ss_size };

            signal_set_altstack(proc, f->useresp, &ss);
        }
    }
    else
    {
        struct sigframe fr;

        bad = copy_from_user(proc->page_directory, &fr, f->useresp - 8, sizeof(fr)) != 0 ||
              restore_context(proc, f, &fr.sc) != 0;

        if (!bad)
            set_mask(proc, fr.sc.oldmask | ((ksigset_t)fr.extramask << 32));
    }

    if (bad)
    {
        force_segv(proc);
        return 0;
    }

    /* The interrupted code's eax: syscall_handler stores the result there. */
    return (int32_t)f->eax;
}
