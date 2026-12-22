#include "include/signal.h"
#include "include/process.h"
#include "include/paging.h"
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

/* i386 layouts; the x86-64 kernel gets ia32 compat versions in ROADMAP 64-2. */
#ifndef __x86_64__
_Static_assert(sizeof(siginfo_t) == 128, "siginfo_t must match Linux");
#endif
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

void signal_get_altstack(const process_t *proc, uaddr_t sp, stack_t *out)
{
    out->ss_sp = (void *)proc->ss_sp;
    out->ss_size = proc->ss_size;
    out->ss_flags = !proc->ss_size ? SS_DISABLE
                  : (int)((on_altstack(proc, sp) ? SS_ONSTACK : 0) | proc->ss_flags);
}

int signal_set_altstack(process_t *proc, uaddr_t sp, const stack_t *ss)
{
    uint32_t mode = (uint32_t)ss->ss_flags & ~SS_AUTODISARM;

    if (on_altstack(proc, sp))
        return -EPERM;

    if (mode != 0 && mode != SS_ONSTACK && mode != SS_DISABLE)
        return -EINVAL;

    if (mode == SS_DISABLE)
    {
        proc->ss_sp = proc->ss_size = proc->ss_flags = 0;
        return 0;
    }

    if (ss->ss_size < MINSIGSTKSZ)
        return -ENOMEM;

    proc->ss_sp = (uaddr_t)ss->ss_sp;
    proc->ss_size = ss->ss_size;
    proc->ss_flags = (uint32_t)ss->ss_flags & SS_AUTODISARM;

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

/*
 * Pushes the frame for sig on proc's user stack and points frame f at the
 * handler. Returns 0, or -1 if the stack cannot take it.
 */
static int setup_frame(process_t *proc, registers_t *f, int sig,
                       const struct k_sigaction *act, const sig_source_t *src)
{
    pte_t *pd = proc->page_directory;
    uint32_t sp = frame_user_sp(f);     /* an i386 frame: 32-bit addresses */
    uint32_t fpstate = 0;
    uint8_t fpu[FPU_STATE_SIZE];
    stack_t altstack;

    /* After sigsuspend, the handler returns to the mask from before it. */
    ksigset_t old = proc->sig_restore_mask ? proc->sig_saved_mask : proc->sig_mask;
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

    uint32_t restorer = (act->flags & SA_RESTORER) ? (uint32_t)(uintptr_t)act->restorer : 0;

    if (act->flags & SA_SIGINFO)
    {
        struct rt_sigframe fr;

        /* As after a call: esp + 4 is 16-byte aligned at the handler's first instruction. */
        sp = ((sp - sizeof(fr) + 4) & ~15u) - 4;

        memset(&fr, 0, sizeof(fr));
        fr.sig = sig;
        fr.pinfo = sp + __builtin_offsetof(struct rt_sigframe, info);
        fr.puc = sp + __builtin_offsetof(struct rt_sigframe, uc);
        fr.pretcode = restorer ? restorer : sp + __builtin_offsetof(struct rt_sigframe, retcode);
        process_fill_siginfo(&fr.info, sig, src);
        fr.uc.uc_stack = altstack;
        save_context(&fr.uc.uc_mcontext, f, fpstate, old_lo, src);
        fr.uc.uc_sigmask[0] = old_lo;
        fr.uc.uc_sigmask[1] = old_hi;

        /* mov $SYS_RT_SIGRETURN, %eax; int $0x80 */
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
        fr.pretcode = restorer ? restorer : sp + __builtin_offsetof(struct sigframe, retcode);
        save_context(&fr.sc, f, fpstate, old_lo, src);
        fr.extramask = old_hi;

        /* pop %eax; mov $SYS_SIGRETURN, %eax; int $0x80 */
        static const uint8_t code[8] = { 0x58, 0xB8, SYS_SIGRETURN, 0, 0, 0, 0xCD, 0x80 };
        memcpy(fr.retcode, code, sizeof(code));

        if (copy_to_user(pd, sp, &fr, sizeof(fr)) != 0)
            return -1;

        f->eax = (uint32_t)sig;
        f->edx = 0;
        f->ecx = 0;
    }

    f->useresp = sp;
    frame_set_ip(f, (uint32_t)(uintptr_t)act->handler);     /* ia32: a 32-bit address */
    f->eflags &= ~(EFLAGS_TF | EFLAGS_DF | EFLAGS_RF);
    f->cs = USER32_CS;
    f->ss = f->ds = f->es = USER_DS;

    /* The handler runs with sa_mask, and its own signal unless SA_NODEFER. */
    proc->sig_restore_mask = 0;
    set_mask(proc, old | act->mask[0] | ((ksigset_t)act->mask[1] << 32) |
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
        struct k_sigaction act = G(proc)->sig_actions[sig];

        if (act.handler == SIG_IGN)
            continue;

        if (act.handler == SIG_DFL)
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

int32_t signal_sigreturn(registers_t *f, int rt)
{
    process_t *proc = process_current();

    if (!proc || proc->type != PROCESS_USER)
        return -EPERM;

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
            signal_set_altstack(proc, f->useresp, &fr.uc.uc_stack);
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
