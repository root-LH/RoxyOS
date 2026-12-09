#include "include/process.h"
#include "include/string.h"
#include "include/scheduler.h"
#include "include/pit.h"
#include "include/tss.h"
#include "include/syscall.h"
#include "include/panic.h"
#include "include/paging.h"
#include "include/cpu.h"
#include "include/file.h"
#include "include/memory.h"

#include "include/printk.h"

extern void process_start_asm(registers_t *frame) __attribute__((noreturn));

/*
 * Kernel stack of each slot: taken from the kernel heap the first time the
 * slot is used and kept for its next processes (not in .bss: the image
 * with its .bss must stay below the EBDA, kernel/linker.ld).
 */
static uint8_t *kernel_stacks[MAX_PROCESS];

static process_t process_table[MAX_PROCESS];
static process_t *current_process = 0;

process_t *process_current(void)
{
    return current_process;
}

void process_set_current(process_t *proc)
{
    current_process = proc;
}

process_t *process_get_slot(int i)
{
    if (i < 0 || i >= MAX_PROCESS)
        return 0;

    return &process_table[i];
}

const char *process_state_name(process_state_t state)
{
    switch (state)
    {
        case PROCESS_UNUSED:  return "UNUSED";
        case PROCESS_READY:   return "READY";
        case PROCESS_RUNNING: return "RUNNING";
        case PROCESS_BLOCKED: return "SLEEP";
        case PROCESS_EXITED:  return "ZOMBIE";
        case PROCESS_WAITING: return "WAIT";
    }

    return "?";
}

void process_set_name(process_t *proc, const char *name)
{
    /* Keep only the last path component, truncated to fit. */
    for (const char *p = name; *p; p++)
    {
        if (*p == '/')
            name = p + 1;
    }

    uint32_t i = 0;

    for (; name[i] && i < PROCESS_NAME_LEN - 1; i++)
        proc->name[i] = name[i];

    proc->name[i] = '\0';
}

process_t *process_find(uint32_t pid)
{
    for (int i = 0; i < MAX_PROCESS; i++)
    {
        process_t *proc = &process_table[i];

        if (proc->state != PROCESS_UNUSED && proc->pid == pid)
            return proc;
    }

    return 0;
}

/*
 * Claims a free slot and gives it a pid and a kernel stack with room for
 * the initial trap frame. The process is not runnable until the caller
 * fills in the frame and calls scheduler_add().
 */
static process_t *process_alloc(process_type_t type)
{
    /* Kernel threads count from 1, user processes from 1000. */
    static uint32_t next_kernel_pid = 1;
    static uint32_t next_user_pid = 1000;

    process_reap();

    uint32_t flags = irq_save();

    for (int i = 0; i < MAX_PROCESS; i++)
    {
        process_t *proc = &process_table[i];

        if (proc->state != PROCESS_UNUSED)
            continue;

        if (!kernel_stacks[i] && !(kernel_stacks[i] = kmalloc(PROCESS_STACK_SIZE)))
            break;

        memset(proc, 0, sizeof(process_t));

        proc->pid = type == PROCESS_USER ? next_user_pid++ : next_kernel_pid++;
        proc->pgid = type == PROCESS_USER ? proc->pid : 0;
        proc->type = type;
        proc->state = PROCESS_READY;

        strcpy(proc->cwd, "/");
        proc->umask = 022;

        proc->kernel_stack = kernel_stacks[i];
        proc->trapframe = (registers_t *)
            (proc->kernel_stack + PROCESS_STACK_SIZE - sizeof(registers_t));

        memset(proc->trapframe, 0, sizeof(registers_t));

        irq_restore(flags);
        return proc;
    }

    irq_restore(flags);
    return 0;
}

/*
 * A kernel thread whose entry function returns lands here: the initial
 * trap frame puts this address where `ret` will pop it (see below).
 */
static void kernel_thread_return(void)
{
    process_exit(0);
}

process_t *process_create_kernel(void (*entry)(void))
{
    process_t *proc = process_alloc(PROCESS_KERNEL);

    if (!proc)
        return 0;

    registers_t *tf = proc->trapframe;

    tf->gs = tf->fs = tf->es = tf->ds = 0x10;

    tf->eip = (uint32_t)entry;
    tf->cs = 0x08;
    tf->eflags = 0x202;

    /*
     * A ring 0 -> ring 0 iret does not pop useresp/ss, so after the
     * first iret ESP points at the useresp slot. Storing the exit
     * trampoline there makes it the return address of entry().
     */
    tf->useresp = (uint32_t)kernel_thread_return;

    return proc;
}

process_t *process_create_user(uint32_t *page_directory,
                               uint32_t entry, uint32_t user_esp)
{
    process_t *proc = process_alloc(PROCESS_USER);

    if (!proc)
        return 0;

    proc->page_directory = page_directory;

    registers_t *tf = proc->trapframe;

    tf->gs = tf->fs = tf->es = tf->ds = 0x23;

    /* First schedule irets straight into ring 3 with this frame. */
    tf->eip = entry;
    tf->cs = 0x1B;
    tf->eflags = 0x202;
    tf->useresp = user_esp;
    tf->ss = 0x23;

    return proc;
}

int process_fork(registers_t *frame)
{
    process_t *parent = current_process;

    if (!parent || parent->type != PROCESS_USER)
        return -EPERM;

    uint32_t *pd = vmm_clone_address_space(parent->page_directory);

    if (!pd)
        return -ENOMEM;

    process_t *child = process_alloc(PROCESS_USER);

    if (!child)
    {
        vmm_destroy_address_space(pd);
        return -EAGAIN;     /* process table full */
    }

    child->page_directory = pd;
    child->heap_start = parent->heap_start;
    child->brk = parent->brk;
    child->parent = parent;
    child->pgid = parent->pgid;
    memcpy(child->name, parent->name, PROCESS_NAME_LEN);
    strcpy(child->cwd, parent->cwd);
    strcpy(child->exe, parent->exe);

    fd_copy(child, parent);
    fpu_copy(child, parent);
    memcpy(child->tls, parent->tls, sizeof(child->tls));
    memcpy(child->sig_actions, parent->sig_actions, sizeof(child->sig_actions));
    memcpy(child->sig_mask, parent->sig_mask, sizeof(child->sig_mask));
    /* Pending signals and the interval timer are not inherited. */
    child->umask = parent->umask;

    /* The child resumes from the same int 0x80, with fork() returning 0. */
    *child->trapframe = *frame;
    child->trapframe->eax = 0;

    klog("[proc] pid %u forked pid %u\n", parent->pid, child->pid);

    scheduler_add(child);

    return (int)child->pid;
}

int process_waitpid(int pid, int *status, int options)
{
    process_t *self = current_process;

    if (!self)
        return -ECHILD;

    uint32_t flags = irq_save();

    while (1)
    {
        int found = 0;

        for (int i = 0; i < MAX_PROCESS; i++)
        {
            process_t *child = &process_table[i];

            if (child->state == PROCESS_UNUSED || child->parent != self)
                continue;

            if (pid > 0 ? child->pid != (uint32_t)pid
                : pid == 0 ? child->pgid != self->pgid
                : pid < -1 ? child->pgid != (uint32_t)-pid : 0)
                continue;

            found = 1;

            if ((options & WUNTRACED) && child->stopped && !child->stop_reported &&
                child->state != PROCESS_EXITED)
            {
                child->stop_reported = 1;

                if (status)
                    *status = WSTOP_STATUS(child->stop_sig);

                irq_restore(flags);
                return (int)child->pid;
            }

            if (child->state != PROCESS_EXITED)
                continue;

            int child_pid = (int)child->pid;

            if (status)
                *status = child->term_sig ? WTERM_STATUS(child->term_sig)
                                          : WEXIT_STATUS(child->exit_code);

            /* Exit code collected: let process_reap() free the slot. */
            child->parent = 0;

            irq_restore(flags);

            process_reap();

            return child_pid;
        }

        if (!found || (options & WNOHANG))
        {
            irq_restore(flags);
            return found ? 0 : -ECHILD;
        }

        /* process_kill() and stop_now() wake us when one of our children exits or stops. */
        if (wait_queue_sleep(&self->child_wq, 1) < 0)
        {
            irq_restore(flags);
            return -EINTR;
        }
    }
}

/*
 * Ends proc, which was killed (proc->killed), with its kill_code: 128 +
 * the signal, which the wait status reports as the signal.
 */
static void kill_with_code(process_t *proc)
{
    if (!proc->kill_code)
        proc->kill_code = EXIT_KILLED;

    if (proc->kill_code > 128 && proc->kill_code < 128 + NSIG)
        proc->term_sig = proc->kill_code - 128;

    process_kill(proc, proc->kill_code);
}

/* Ends proc with exit code `code` (128 + signal); see process_send_signal. */
static void terminate(process_t *proc, int code)
{
    proc->killed = 1;

    if (!proc->kill_code)
        proc->kill_code = code;

    /*
     * The latest trap frame says where the process is. For the caller of
     * kill() it is the int 0x80 frame (user mode); from an IRQ it is the
     * interrupted context, which may be in the middle of a syscall. A
     * stopped process always stopped in user mode.
     */
    if ((proc->trapframe->cs & 3) == 3)
    {
        /*
         * Running or preempted in user mode: it holds no kernel state, so
         * it can go right away. (Ourselves: the trap path switches away.)
         */
        kill_with_code(proc);
    }
    else if (proc->state == PROCESS_WAITING && proc->wait_interruptible)
    {
        /* Asleep in a syscall: wake it so the syscall fails and it exits. */
        wait_queue_cancel(proc);
        proc->state = PROCESS_READY;
        scheduler_request_resched();
    }
    /* Otherwise it exits when its current syscall returns (syscall_handler). */
}

static uint32_t sig_bit(int sig)
{
    return 1u << (sig - 1);
}

static int is_caught(const struct k_sigaction *act)
{
    return act->handler != SIG_DFL && act->handler != SIG_IGN;
}

/* A sleep that a signal may cut short ends now: the syscall fails with -EINTR. */
static void interrupt_sleep(process_t *proc)
{
    if (proc->state == PROCESS_WAITING && proc->wait_interruptible)
    {
        wait_queue_cancel(proc);
        proc->state = PROCESS_READY;
        scheduler_request_resched();
    }
}

/* Leaves sig pending on proc until it is delivered (signal_deliver). */
static void queue_signal(process_t *proc, int sig, const sig_source_t *src)
{
    proc->sig_pending |= sig_bit(sig);
    proc->sig_info[sig] = *src;

    if (!(proc->sig_mask[0] & sig_bit(sig)))
        interrupt_sleep(proc);
}

static int is_stop_signal(int sig)
{
    return sig == SIGSTOP || sig == SIGTSTP || sig == SIGTTIN || sig == SIGTTOU;
}

static void signal_process(process_t *proc, int sig, const sig_source_t *src);

/*
 * Tells proc's parent that proc exited, was killed, stopped or continued
 * (SIGCHLD, CLD_*), and wakes it if it waits.
 */
static void notify_parent(process_t *proc, int code, int status)
{
    process_t *parent = proc->parent;

    if (!parent)
        return;

    const struct k_sigaction *act = &parent->sig_actions[SIGCHLD];

    if (!((code == CLD_STOPPED || code == CLD_CONTINUED) && (act->flags & SA_NOCLDSTOP)))
    {
        sig_source_t src = { code, proc->pid, status, 0 };

        if (parent->state != PROCESS_EXITED && parent->type == PROCESS_USER)
            signal_process(parent, SIGCHLD, &src);
    }

    wait_queue_wake_all(&parent->child_wq);
}

/* Freezes proc where it is (in user mode) and tells its parent. */
static void stop_now(process_t *proc, int sig)
{
    proc->sig_stop = 0;
    proc->stopped = 1;
    proc->stop_sig = sig;
    proc->stop_reported = 0;

    klog("[proc] pid %u stopped (signal %d)\n", proc->pid, sig);

    notify_parent(proc, CLD_STOPPED, sig);

    if (proc == current_process)
        scheduler_request_resched();
}

/*
 * The default action of sig on a live user process: ignore, stop or end
 * it. Interrupts are off.
 */
static void default_action(process_t *proc, int sig)
{
    if (is_stop_signal(sig))
    {
        if (proc->stopped || proc->killed)
            return;

        if ((proc->trapframe->cs & 3) == 3)
        {
            stop_now(proc, sig);
            return;
        }

        /* Inside a syscall: it stops on the way out (process_syscall_exit). */
        proc->sig_stop = sig;
        interrupt_sleep(proc);
        return;
    }

    if (sig == SIGCHLD || sig == SIGURG || sig == SIGWINCH || sig == SIGCONT)
        return;

    terminate(proc, 128 + sig);
}

/*
 * Sends sig to one live user process. Interrupts are off. SIGKILL ends it
 * and SIGCONT continues it whatever its handlers say; otherwise a caught
 * or blocked signal waits to be delivered, an ignored one is dropped and
 * the rest take their default action now.
 */
static void signal_process(process_t *proc, int sig, const sig_source_t *src)
{
    if (sig == 0)
        return;

    if (sig == SIGKILL)
    {
        terminate(proc, 128 + SIGKILL);
        return;
    }

    struct k_sigaction *act = &proc->sig_actions[sig];

    if (sig == SIGCONT)
    {
        proc->sig_stop = 0;

        /* A stop signal waiting behind a mask is cancelled. */
        proc->sig_pending &= ~(sig_bit(SIGSTOP) | sig_bit(SIGTSTP) | sig_bit(SIGTTIN) | sig_bit(SIGTTOU));

        if (proc->stopped)
        {
            proc->stopped = 0;
            klog("[proc] pid %u continued\n", proc->pid);
            notify_parent(proc, CLD_CONTINUED, SIGCONT);
            scheduler_request_resched();
        }

        if (is_caught(act))
            queue_signal(proc, sig, src);

        return;
    }

    if (act->handler == SIG_IGN)
        return;

    /* A stop signal cancels a pending SIGCONT. */
    if (is_stop_signal(sig))
        proc->sig_pending &= ~sig_bit(SIGCONT);

    if (is_caught(act) || (proc->sig_mask[0] & sig_bit(sig)))
    {
        queue_signal(proc, sig, src);
        return;
    }

    default_action(proc, sig);
}

void process_fault_signal(process_t *proc, int sig, int code, uint32_t addr)
{
    uint32_t flags = irq_save();
    const struct k_sigaction *act = &proc->sig_actions[sig];

    if (is_caught(act) && !(proc->sig_mask[0] & sig_bit(sig)))
    {
        sig_source_t src = { code, 0, 0, addr };

        queue_signal(proc, sig, &src);
    }
    else
    {
        /* Ignored, blocked or not caught: a fault cannot be skipped, the process ends. */
        proc->killed = 1;
        proc->kill_code = 128 + sig;
        kill_with_code(proc);
    }

    irq_restore(flags);
}

int process_next_signal(process_t *proc)
{
    uint32_t ready = proc->sig_pending & ~proc->sig_mask[0];

    return ready ? __builtin_ctz(ready) + 1 : 0;
}

sig_source_t process_take_signal(process_t *proc, int sig)
{
    proc->sig_pending &= ~sig_bit(sig);

    return proc->sig_info[sig];
}

void process_default_signal(process_t *proc, int sig)
{
    default_action(proc, sig);
}

int process_send_signal_code(int pid, int sig, int code)
{
    if (sig < 0 || sig >= NSIG)
        return -EINVAL;

    process_t *self = current_process;
    sig_source_t src = { code, code != SI_KERNEL && self && self->type == PROCESS_USER ? self->pid : 0, 0, 0 };
    uint32_t flags = irq_save();

    if (pid > 0)
    {
        process_t *proc = process_find((uint32_t)pid);
        int err = 0;

        if (!proc || proc->state == PROCESS_EXITED)
            err = -ESRCH;
        else if (proc->type != PROCESS_USER)
            err = -EPERM;
        else
            signal_process(proc, sig, &src);

        irq_restore(flags);
        return err;
    }

    uint32_t pgid = (uint32_t)-pid;

    if (pid == 0)
        pgid = self ? self->pgid : 0;

    /* Collect first: ending a process changes the table. */
    uint32_t members[MAX_PROCESS];
    int count = 0;

    for (int i = 0; pgid && i < MAX_PROCESS; i++)
    {
        process_t *proc = &process_table[i];

        if (proc->state != PROCESS_UNUSED && proc->state != PROCESS_EXITED &&
            proc->type == PROCESS_USER && proc->pgid == pgid)
            members[count++] = proc->pid;
    }

    for (int i = 0; i < count; i++)
    {
        process_t *proc = process_find(members[i]);

        if (proc && proc->state != PROCESS_EXITED)
            signal_process(proc, sig, &src);
    }

    irq_restore(flags);

    return count ? 0 : -ESRCH;
}

int process_send_signal(int pid, int sig)
{
    return process_send_signal_code(pid, sig, SI_USER);
}

int process_signal_kill(uint32_t pid)
{
    return process_send_signal((int)pid, SIGKILL);
}

int process_interrupted(process_t *proc)
{
    return proc->killed || proc->sig_stop || process_next_signal(proc) != 0;
}

void process_check_itimers(uint32_t now)
{
    for (int i = 0; i < MAX_PROCESS; i++)
    {
        process_t *proc = &process_table[i];

        if (proc->state == PROCESS_UNUSED || proc->state == PROCESS_EXITED ||
            !proc->itimer_deadline || (int32_t)(now - proc->itimer_deadline) < 0)
            continue;

        proc->itimer_deadline = proc->itimer_interval ? now + proc->itimer_interval : 0;

        if (proc->itimer_deadline == 0 && proc->itimer_interval)
            proc->itimer_deadline = 1;

        sig_source_t src = { SI_KERNEL, 0, 0, 0 };

        signal_process(proc, SIGALRM, &src);
    }
}

void process_syscall_exit(process_t *proc, registers_t *r, uint32_t nr)
{
    if (proc->state == PROCESS_EXITED)
        return;

    /* A process killed while inside the kernel exits here, holding no kernel state. */
    if (proc->killed)
    {
        kill_with_code(proc);
        return;
    }

    uint32_t flags = irq_save();

    if (proc->sig_stop)
    {
        /*
         * A call cut short by the stop runs again from the start when the
         * process continues: back to the int 0x80 (2 bytes) with the call
         * number in eax. The argument registers are unchanged.
         */
        if ((int32_t)r->eax == -EINTR && nr != SYS_SIGRETURN && nr != SYS_RT_SIGRETURN)
        {
            r->eip -= 2;
            r->eax = nr;
        }

        /* Still the frame of this call: a nested sleep may have left another. */
        proc->trapframe = r;
        stop_now(proc, proc->sig_stop);
    }

    irq_restore(flags);
}

/* The group the shell is waiting for; Ctrl+C, Ctrl+Z and Ctrl+\ go to it. */
static uint32_t foreground_pgid = 0;

void process_set_foreground(uint32_t pgid)
{
    foreground_pgid = pgid;
}

uint32_t process_get_foreground(void)
{
    return foreground_pgid;
}

int process_signal_foreground(int sig)
{
    uint32_t flags = irq_save();
    int count = 0;

    if (foreground_pgid)
    {
        for (int i = 0; i < MAX_PROCESS; i++)
        {
            process_t *proc = &process_table[i];

            if (proc->state != PROCESS_UNUSED && proc->state != PROCESS_EXITED &&
                proc->type == PROCESS_USER && proc->pgid == foreground_pgid)
                count++;
        }

        if (count)
            process_send_signal_code(-(int)foreground_pgid, sig, SI_KERNEL);
    }

    irq_restore(flags);

    return count;
}

int process_group_exists(uint32_t pgid)
{
    uint32_t flags = irq_save();
    int found = 0;

    for (int i = 0; i < MAX_PROCESS && !found; i++)
    {
        process_t *proc = &process_table[i];

        found = proc->state != PROCESS_UNUSED && proc->state != PROCESS_EXITED &&
                proc->type == PROCESS_USER && proc->pgid == pgid;
    }

    irq_restore(flags);

    return found;
}

int process_setpgid(uint32_t pid, uint32_t pgid)
{
    process_t *self = current_process;

    if (!self || self->type != PROCESS_USER)
        return -EPERM;

    uint32_t flags = irq_save();
    process_t *proc = pid ? process_find(pid) : self;
    int result = -ESRCH;

    if (proc && proc->type == PROCESS_USER && proc->state != PROCESS_EXITED &&
        (proc == self || proc->parent == self))
    {
        proc->pgid = pgid ? pgid : proc->pid;
        result = 0;
    }

    irq_restore(flags);

    return result;
}

static int32_t process_sbrk(process_t *proc, int32_t increment)
{
    uint32_t old_brk = proc->brk;
    uint32_t new_brk = old_brk + (uint32_t)increment;

    if (increment == 0)
        return (int32_t)old_brk;

    uint32_t first = PAGE_ALIGN_UP(old_brk);

    if (increment > 0)
    {
        if (new_brk < old_brk || new_brk > USER_HEAP_LIMIT)
            return -ENOMEM;

        uint32_t last = PAGE_ALIGN_UP(new_brk);

        /*
         * Refuse up front what cannot fit, instead of taking every free
         * frame (with interrupts off) only to give them all back.
         */
        if ((last - first) / PAGE_SIZE > pmm_free_frame_count())
            return -ENOMEM;

        for (uint32_t va = first; va < last; va += PAGE_SIZE)
        {
            uint32_t frame = (uint32_t)pmm_alloc_frame();

            if (frame)
            {
                memset((void *)P2V(frame), 0, PAGE_SIZE);

                if (vmm_map(proc->page_directory, va, frame,
                            PAGE_PRESENT | PAGE_WRITABLE | PAGE_USER) == 0)
                    continue;

                pmm_free_frame((void *)frame);
            }

            /* Out of memory: undo this call's pages. */
            for (uint32_t undo = first; undo < va; undo += PAGE_SIZE)
                pmm_free_frame((void *)vmm_unmap(proc->page_directory, undo));

            return -ENOMEM;
        }
    }
    else
    {
        if (new_brk < proc->heap_start || new_brk > old_brk)
            return -EINVAL;

        for (uint32_t va = PAGE_ALIGN_UP(new_brk); va < first; va += PAGE_SIZE)
        {
            uint32_t frame = vmm_unmap(proc->page_directory, va);

            if (frame)
                pmm_free_frame((void *)frame);
        }
    }

    proc->brk = new_brk;

    return (int32_t)old_brk;
}

uint32_t process_brk(process_t *proc, uint32_t addr)
{
    /* Growth past 2 GB could never be backed by memory anyway. */
    if (addr < proc->heap_start || addr > USER_HEAP_LIMIT ||
        (addr > proc->brk && addr - proc->brk > 0x7FFFFFFFu))
        return proc->brk;

    process_sbrk(proc, (int32_t)(addr - proc->brk));

    return proc->brk;
}

/* Selector of TLS entry i as user code loads it. */
#define TLS_SELECTOR(i) ((((i) + GDT_TLS_FIRST) << 3) | 3)

/* Linux's "empty" user_desc: clears the entry. */
static int user_desc_empty(const struct user_desc *d)
{
    return d->base_addr == 0 && d->limit == 0 &&
           (d->flags == 0 ||
            d->flags == (USER_DESC_READ_EXEC_ONLY | USER_DESC_SEG_NOT_PRESENT));
}

static uint64_t user_desc_encode(const struct user_desc *d)
{
    uint32_t base = d->base_addr, limit = d->limit;
    uint32_t contents = (d->flags & USER_DESC_CONTENTS) >> 1;

    /* Present, DPL 3, code/data; type: data, writable unless read-only, expand-down. */
    uint32_t access = 0x60 | 0x10 | 0x01;

    if (!(d->flags & USER_DESC_SEG_NOT_PRESENT))
        access |= 0x80;

    if (!(d->flags & USER_DESC_READ_EXEC_ONLY))
        access |= 0x02;

    if (contents == 1)
        access |= 0x04;

    uint32_t gran = ((d->flags & USER_DESC_LIMIT_IN_PAGES) ? 0x80 : 0) |
                    ((d->flags & USER_DESC_SEG_32BIT) ? 0x40 : 0) |
                    ((d->flags & USER_DESC_USEABLE) ? 0x10 : 0) |
                    ((limit >> 16) & 0x0F);

    uint32_t lo = (limit & 0xFFFF) | ((base & 0xFFFF) << 16);
    uint32_t hi = ((base >> 16) & 0xFF) | (access << 8) | (gran << 16) | (base & 0xFF000000);

    return ((uint64_t)hi << 32) | lo;
}

/* A selector in the frame for entry i would fault on the way out once the entry is gone. */
static void drop_selector(registers_t *frame, int i)
{
    if (!frame)
        return;

    if ((frame->gs & ~3u) == (TLS_SELECTOR(i) & ~3u))
        frame->gs = 0;

    if ((frame->fs & ~3u) == (TLS_SELECTOR(i) & ~3u))
        frame->fs = 0;
}

int process_set_thread_area(process_t *proc, registers_t *frame, struct user_desc *desc)
{
    int i = (int)desc->entry_number;

    if (desc->entry_number == 0xFFFFFFFFu)
    {
        for (i = 0; i < GDT_TLS_COUNT && proc->tls[i]; i++)
            ;

        if (i == GDT_TLS_COUNT)
            return -ESRCH;              /* as Linux: no free entry */

        desc->entry_number = (unsigned int)(i + GDT_TLS_FIRST);
    }
    else
    {
        i -= GDT_TLS_FIRST;

        if (i < 0 || i >= GDT_TLS_COUNT)
            return -EINVAL;
    }

    if (user_desc_empty(desc))
    {
        proc->tls[i] = 0;
        drop_selector(frame, i);
    }
    else
    {
        /* Data segments only (contents 0 or 1). */
        if (((desc->flags & USER_DESC_CONTENTS) >> 1) > 1)
            return -EINVAL;

        proc->tls[i] = user_desc_encode(desc);
    }

    if (proc == current_process)
        gdt_load_tls(proc->tls);

    return 0;
}

void process_clear_tls(process_t *proc, registers_t *frame)
{
    for (int i = 0; i < GDT_TLS_COUNT; i++)
    {
        proc->tls[i] = 0;
        drop_selector(frame, i);
    }

    proc->clear_child_tid = 0;

    if (proc == current_process)
        gdt_load_tls(proc->tls);
}

void process_reset_signals(process_t *proc)
{
    proc->sig_restore_mask = 0;

    for (int sig = 1; sig < NSIG; sig++)
    {
        struct k_sigaction *act = &proc->sig_actions[sig];

        if (act->handler != SIG_IGN)
            memset(act, 0, sizeof(*act));
    }
}

void process_block(void)
{
    scheduler_request_resched();

    /* isr128 sees the resched request and switches to the next process. */
    asm volatile("int $0x80" : : "a"(SYS_SCHED_YIELD) : "memory");
}

void process_yield(void)
{
    process_block();
}

void process_kill(process_t *proc, int code)
{
    if (!proc)
        return;

    if (proc->state == PROCESS_UNUSED || proc->state == PROCESS_EXITED)
        return;

    wait_queue_cancel(proc);
    fd_close_all(proc);
    fpu_release(proc);

    proc->state = PROCESS_EXITED;
    proc->exit_code = code;
    proc->stopped = 0;
    proc->sig_stop = 0;

    klog("[proc] pid %u exited (code %d)\n", proc->pid, code);

    /*
     * Orphans have nobody to wait for them: reap them automatically. A
     * stopped orphan would never be continued (its shell is gone), so it
     * is hung up (SIGHUP), as in Unix.
     */
    for (int i = 0; i < MAX_PROCESS; i++)
    {
        process_t *child = &process_table[i];

        if (child->parent != proc)
            continue;

        child->parent = 0;

        if (child->stopped && child->state != PROCESS_EXITED)
            terminate(child, 128 + SIGHUP);
    }

    /*
     * A parent that ignores SIGCHLD (or set SA_NOCLDWAIT) does not collect
     * exit codes: the child is reaped by itself, as in POSIX.
     */
    process_t *parent = proc->parent;

    if (parent && parent->type == PROCESS_USER &&
        (parent->sig_actions[SIGCHLD].handler == SIG_IGN ||
         (parent->sig_actions[SIGCHLD].flags & SA_NOCLDWAIT)))
    {
        proc->parent = 0;
        wait_queue_wake_all(&parent->child_wq);
    }
    else
    {
        notify_parent(proc, proc->term_sig ? CLD_KILLED : CLD_EXITED,
                      proc->term_sig ? proc->term_sig : (code & 0xFF));
    }

    if (proc == current_process)
        scheduler_request_resched();
}

int process_wait(process_t *child)
{
    if (!child)
        return -1;

    int pid = (int)child->pid;
    int code;

    for (;;)
    {
        if (process_waitpid(pid, &code, WUNTRACED) < 0)
            return -1;

        if ((code & 0xFF) != 0x7F)
            return (code & 0x7F) ? 128 + (code & 0x7F) : (code >> 8) & 0xFF;

        process_send_signal(pid, SIGCONT);
    }
}

void process_exit(int code)
{
    /*
     * Go through the syscall gate so the switch happens on the normal
     * trap path (isr128 -> process_reschedule_from_trap), without faking
     * a timer interrupt.
     */
    asm volatile("int $0x80" : : "a"(SYS_EXIT), "b"(code) : "memory");

    /* An exited process is never scheduled again. */
    panic("process_exit: pid %u resumed after exit",
          current_process ? current_process->pid : 0);
}

void process_reap(void)
{
    uint32_t flags = irq_save();

    for (int i = 0; i < MAX_PROCESS; i++)
    {
        process_t *proc = &process_table[i];

        if (proc->state != PROCESS_EXITED)
            continue;

        /* Its kernel stack is still in use until we switch away from it. */
        if (proc == current_process)
            continue;

        /* The parent has not collected the exit code yet. */
        if (proc->parent)
            continue;

        scheduler_remove(proc);

        /*
         * Safe: we are running on another process's stack and CR3, so the
         * zombie's directory is no longer active.
         */
        if (proc->page_directory)
            vmm_destroy_address_space(proc->page_directory);

        klog("[proc] reaped pid %u (slot %d)\n", proc->pid, i);

        memset(proc, 0, sizeof(process_t));
        proc->state = PROCESS_UNUSED;
    }

    irq_restore(flags);
}

void process_sleep(uint32_t ticks)
{
    process_t *proc = process_current();

    proc->wakeup_tick = pit_get_ticks() + ticks;
    proc->state = PROCESS_BLOCKED;

    /* scheduler_wakeup() makes it READY again on the timer IRQ. */
    process_block();
}

void process_start(process_t *first)
{
    current_process = first;
    first->state = PROCESS_RUNNING;
    fpu_switch_to(first);
    gdt_load_tls(first->type == PROCESS_USER ? first->tls : 0);

    tss_set_kernel_stack(
        (uint32_t)(first->kernel_stack + PROCESS_STACK_SIZE)
    );

    process_start_asm(first->trapframe);
}

registers_t *process_reschedule_from_trap(registers_t *frame)
{
    process_t *current_proc = process_current();

    if (!current_proc)
        return frame;

    current_proc->trapframe = frame;

    /* Free zombies from earlier switches; current_proc is skipped. */
    process_reap();

    process_t *next = scheduler_schedule();

    if (!next || next == current_proc)
    {
        if (current_proc->state == PROCESS_EXITED)
            panic("scheduler: no process to run after pid %u exited",
                  current_proc->pid);

        return frame;
    }

    if (current_proc->state == PROCESS_RUNNING)
        current_proc->state = PROCESS_READY;

    next->state = PROCESS_RUNNING;

    process_set_current(next);

    /* Kernel threads run on the kernel directory (page_directory == 0). */
    vmm_switch(next->page_directory);
    fpu_switch_to(next);

    /* Before the pop %gs on the way out of this trap reads the descriptor. */
    gdt_load_tls(next->type == PROCESS_USER ? next->tls : 0);

    tss_set_kernel_stack(
        (uint32_t)(next->kernel_stack +
                   PROCESS_STACK_SIZE)
    );

    return next->trapframe;
}
