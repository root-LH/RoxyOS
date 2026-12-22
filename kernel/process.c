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
#include "include/futex.h"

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
        proc->group = proc;
        proc->nr_threads = 1;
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
 * trap frame puts this address where `ret` will pop it (frame_start_kernel).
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

    frame_start_kernel(proc->trapframe, entry, kernel_thread_return);

    return proc;
}

process_t *process_create_user(pte_t *page_directory,
                               uaddr_t entry, uaddr_t user_esp, int native)
{
    process_t *proc = process_alloc(PROCESS_USER);

    if (!proc)
        return 0;

    proc->page_directory = page_directory;
    proc->native = native;

    /* First schedule irets straight into ring 3 with this frame. */
    frame_start_user(proc->trapframe, entry, user_esp, native);

    return proc;
}

/*
 * A new process copying the calling thread (self) and its group: memory,
 * heap break, descriptors, directories, handlers. Not yet scheduled; it
 * resumes from frame with eax = 0. vfork: it borrows the memory instead
 * (the caller must then wait with vfork_wait). 0 with *err set on failure.
 */
static process_t *copy_process(process_t *self, registers_t *frame, int vfork, int *err)
{
    process_t *parent = G(self);
    pte_t *pd = vfork ? self->page_directory : vmm_clone_address_space(self->page_directory);

    if (!pd)
    {
        *err = -ENOMEM;
        return 0;
    }

    process_t *child = process_alloc(PROCESS_USER);

    if (!child)
    {
        if (!vfork)
            vmm_destroy_address_space(pd);

        *err = -EAGAIN;     /* process table full */
        return 0;
    }

    if (vfork)
    {
        child->vfork_of = self;
        self->vfork_child = child;
    }

    child->page_directory = pd;
    child->native = self->native;
    child->heap_start = parent->heap_start;
    child->brk = parent->brk;
    child->parent = parent;
    child->pgid = parent->pgid;
    memcpy(child->name, self->name, PROCESS_NAME_LEN);
    strcpy(child->cwd, parent->cwd);
    strcpy(child->exe, parent->exe);
    child->arg_start = parent->arg_start;
    child->arg_end = parent->arg_end;

    fd_copy(child, parent);
    fpu_copy(child, self);
    memcpy(child->tls, self->tls, sizeof(child->tls));
    child->fs_base = self->fs_base;
    child->gs_base = self->gs_base;
    memcpy(child->sig_actions, parent->sig_actions, sizeof(child->sig_actions));
    child->sig_mask = self->sig_mask;
    child->ss_sp = self->ss_sp;
    child->ss_size = self->ss_size;
    child->ss_flags = self->ss_flags;
    /* Pending signals, the interval timer and the robust list are not inherited. */
    child->umask = parent->umask;

    *child->trapframe = *frame;
    frame_set_syscall_result(child->trapframe, 0);

    return child;
}

int process_vfork_release(process_t *proc)
{
    uint32_t irq = irq_save();
    process_t *child = G(proc);
    process_t *owner = child->vfork_of;

    if (owner)
    {
        /* What the child did to the heap stays, like everything else in the shared memory. */
        G(owner)->brk = child->brk;
        child->vfork_of = 0;
        child->page_directory = 0;
        owner->vfork_child = 0;
        wait_queue_wake_all(&owner->vfork_wq);
    }

    irq_restore(irq);

    return owner != 0;
}

/* Sleeps until self's vfork child gives the memory back. Interrupts off. */
static void vfork_wait(process_t *self)
{
    while (self->vfork_child)
        wait_queue_sleep(&self->vfork_wq, 0);
}

static int fork_or_vfork(registers_t *frame, int vfork)
{
    process_t *self = current_process;
    int err;

    if (!self || self->type != PROCESS_USER)
        return -EPERM;

    uint32_t irq = irq_save();
    process_t *child = copy_process(self, frame, vfork, &err);

    if (!child)
    {
        irq_restore(irq);
        return err;
    }

    int pid = (int)child->pid;      /* the slot may be gone after the wait */

    klog("[proc] pid %u %s pid %u\n", self->pid, vfork ? "vforked" : "forked", child->pid);

    scheduler_add(child);
    vfork_wait(self);
    irq_restore(irq);

    return pid;
}

int process_fork(registers_t *frame)
{
    return fork_or_vfork(frame, 0);
}

int process_vfork(registers_t *frame)
{
    return fork_or_vfork(frame, 1);
}

/* A new thread in self's group, resuming from frame with eax = 0. */
static process_t *new_thread(process_t *self, registers_t *frame, int *err)
{
    process_t *leader = G(self);
    process_t *t = process_alloc(PROCESS_USER);

    if (!t)
    {
        *err = -EAGAIN;
        return 0;
    }

    t->group = leader;
    t->nr_threads = 0;
    t->page_directory = self->page_directory;
    t->native = self->native;
    t->pgid = leader->pgid;
    memcpy(t->name, self->name, PROCESS_NAME_LEN);

    fpu_copy(t, self);
    memcpy(t->tls, self->tls, sizeof(t->tls));
    t->fs_base = self->fs_base;
    t->gs_base = self->gs_base;
    t->sig_mask = self->sig_mask;     /* a new thread has no sigaltstack */

    *t->trapframe = *frame;
    frame_set_syscall_result(t->trapframe, 0);

    leader->nr_threads++;

    return t;
}

int process_clone(registers_t *frame, uint32_t flags, uaddr_t stack,
                  uaddr_t ptid, struct user_desc *tls, uaddr_t tls_base, uaddr_t ctid)
{
    process_t *self = current_process;
    process_t *child;
    int err = 0;

    if (!self || self->type != PROCESS_USER)
        return -EPERM;

    /* As Linux: a thread shares the handlers, which needs shared memory. */
    if (((flags & CLONE_THREAD) && !(flags & CLONE_SIGHAND)) ||
        ((flags & CLONE_SIGHAND) && !(flags & CLONE_VM)))
        return -EINVAL;

    if ((flags & CLONE_THREAD) && (flags & (CLONE_FS | CLONE_FILES)) != (CLONE_FS | CLONE_FILES))
    {
        klog("[clone] pid %u: a thread without CLONE_FS|CLONE_FILES is not supported\n", self->pid);
        return -EINVAL;
    }

    uint32_t irq = irq_save();

    int vfork = !(flags & CLONE_THREAD) && (flags & (CLONE_VM | CLONE_VFORK)) == (CLONE_VM | CLONE_VFORK);

    child = flags & CLONE_THREAD ? new_thread(self, frame, &err) : copy_process(self, frame, vfork, &err);

    if (!child)
    {
        irq_restore(irq);
        return err;
    }

    if (stack)
        frame_set_user_sp(child->trapframe, stack);

    if ((flags & CLONE_SETTLS) && process_is_native(child))
    {
        err = process_set_tls_base(child, 0, tls_base);
    }
    else if (flags & CLONE_SETTLS)
    {
        err = process_set_thread_area(child, child->trapframe, tls);

        /* The thread's %gs: the entry just set (musl loads it itself too). */
        if (err == 0)
            child->trapframe->gs = (tls->entry_number << 3) | 3;
    }

    uint32_t tid = child->pid;

    if (err == 0 && (flags & CLONE_PARENT_SETTID) &&
        copy_to_user(self->page_directory, ptid, &tid, sizeof(tid)) != 0)
        err = -EFAULT;

    if (err == 0 && (flags & CLONE_CHILD_SETTID) &&
        copy_to_user(child->page_directory, ctid, &tid, sizeof(tid)) != 0)
        err = -EFAULT;

    if (err != 0)
    {
        /* Never ran: just end it (a thread is reaped by itself, a process by us). */
        process_kill(child, 0);
        child->parent = 0;
        irq_restore(irq);
        return err;
    }

    if (flags & CLONE_CHILD_CLEARTID)
        child->clear_child_tid = ctid;

    klog("[proc] pid %u: new %s %u\n", self->pid, flags & CLONE_THREAD ? "thread" : "process", tid);

    scheduler_add(child);
    vfork_wait(self);
    irq_restore(irq);

    return (int)tid;
}

int process_waitpid(int pid, int *status, int options)
{
    process_t *self = current_process;

    if (!self)
        return -ECHILD;

    self = G(self);     /* any thread waits for the process's children */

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

            if ((options & WCONTINUED) && child->cont_pending && child->state != PROCESS_EXITED)
            {
                child->cont_pending = 0;

                if (status)
                    *status = WCONT_STATUS;

                irq_restore(flags);
                return (int)child->pid;
            }

            /* A child's group is over once its last thread has exited. */
            if (child->state != PROCESS_EXITED || child->nr_threads > 0)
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
    if (frame_from_user(proc->trapframe))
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

#define sig_bit(sig) SIGBIT(sig)

static int is_caught(const sigact_t *act)
{
    return act->handler != HANDLER_DFL && act->handler != HANDLER_IGN;
}

/* The group has a thread left (an ended group is not signalled). */
static int group_alive(process_t *leader)
{
    return leader->nr_threads > 0;
}

/* Every thread of leader's group that has not exited. */
#define for_each_thread(t, leader) \
    for (process_t *t = process_table; t < process_table + MAX_PROCESS; t++) \
        if (t->state != PROCESS_UNUSED && t->state != PROCESS_EXITED && G(t) == (leader))

/*
 * Ends the whole group of leader: exit_group, or a signal whose default
 * is to end the process (sig != 0). The first reason is the status.
 */
static void terminate_group(process_t *leader, int code, int sig)
{
    if (!leader->group_exiting)
    {
        leader->group_exiting = 1;
        leader->group_code = code;
        leader->group_term_sig = sig;
    }

    for_each_thread(t, leader)
        terminate(t, sig ? 128 + sig : code);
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

/*
 * Queued real-time signals: one entry per sending, from a pool shared by
 * every process (Linux's RLIMIT_SIGPENDING, roughly). A free entry has
 * sig 0.
 */
#define SIGQ_MAX 128

static sigq_t sigq_pool[SIGQ_MAX];

static sigq_t *sigq_alloc(void)
{
    for (int i = 0; i < SIGQ_MAX; i++)
        if (!sigq_pool[i].sig)
            return &sigq_pool[i];

    return 0;
}

/* Takes the oldest queued sig off proc (0 if none); its bit stays while more are left. */
static int sigq_take(process_t *proc, int sig, sig_source_t *out)
{
    sigq_t **link = &proc->sig_queue;
    int found = 0, more = 0;

    while (*link)
    {
        sigq_t *q = *link;

        if (q->sig == sig && !found)
        {
            *out = q->src;
            *link = q->next;
            q->sig = 0;
            q->next = 0;
            found = 1;
            continue;
        }

        more |= q->sig == sig;
        link = &q->next;
    }

    if (!more)
        proc->sig_pending &= ~sig_bit(sig);

    return found;
}

/* Drops every queued sig of proc (sig 0: all of them). */
static void sigq_drop(process_t *proc, int sig)
{
    sigq_t **link = &proc->sig_queue;

    while (*link)
    {
        sigq_t *q = *link;

        if (sig && q->sig != sig)
        {
            link = &q->next;
            continue;
        }

        *link = q->next;
        q->sig = 0;
        q->next = 0;
    }
}

/*
 * Leaves sig pending on thread proc until it is delivered (signal_deliver)
 * or taken (rt_sigtimedwait). A real-time signal queues: -EAGAIN when no
 * entry is left.
 */
static int queue_signal(process_t *proc, int sig, const sig_source_t *src)
{
    if (sig >= SIGRTMIN)
    {
        sigq_t *q = sigq_alloc();

        if (!q)
            return -EAGAIN;

        q->sig = sig;
        q->src = *src;
        q->next = 0;

        sigq_t **link = &proc->sig_queue;

        while (*link)
            link = &(*link)->next;

        *link = q;
    }
    else
    {
        proc->sig_info[sig] = *src;
    }

    proc->sig_pending |= sig_bit(sig);

    if (!(proc->sig_mask & sig_bit(sig)) || (proc->sig_waitset & sig_bit(sig)))
        interrupt_sleep(proc);

    return 0;
}

static int is_stop_signal(int sig)
{
    return sig == SIGSTOP || sig == SIGTSTP || sig == SIGTTIN || sig == SIGTTOU;
}

static int deliver(process_t *leader, process_t *target, int sig, const sig_source_t *src);

/*
 * Tells proc's parent that proc (a group leader) exited, was killed,
 * stopped or continued (SIGCHLD, CLD_*), and wakes it if it waits.
 */
static void notify_parent(process_t *proc, int code, int status)
{
    process_t *parent = proc->parent;

    if (!parent)
        return;

    const sigact_t *act = &parent->sig_actions[SIGCHLD];

    if (!((code == CLD_STOPPED || code == CLD_CONTINUED) && (act->flags & SA_NOCLDSTOP)))
    {
        sig_source_t src = { code, proc->pid, status, 0, 0 };

        if (group_alive(parent) && parent->type == PROCESS_USER)
            deliver(parent, 0, SIGCHLD, &src);
    }

    wait_queue_wake_all(&parent->child_wq);
}

/*
 * Freezes thread proc where it is (in user mode). Once every thread of
 * the group is stopped, the parent hears about it.
 */
static void stop_now(process_t *proc, int sig)
{
    process_t *leader = G(proc);
    int all = 1;

    proc->sig_stop = 0;
    proc->stopped = 1;
    proc->stop_sig = sig;
    leader->cont_pending = 0;

    klog("[proc] pid %u stopped (signal %d)\n", proc->pid, sig);

    for_each_thread(t, leader)
        all &= t->stopped;

    /* waitpid looks at the leader: report the stop only when it is complete. */
    leader->stop_sig = sig;
    leader->stop_reported = !all;

    if (all)
        notify_parent(leader, CLD_STOPPED, sig);

    if (proc == current_process)
        scheduler_request_resched();
}

/* Stops thread proc now (user mode) or on its way out of the kernel. */
static void stop_thread(process_t *proc, int sig)
{
    if (proc->stopped || proc->killed)
        return;

    if (frame_from_user(proc->trapframe))
    {
        stop_now(proc, sig);
        return;
    }

    /* Inside a syscall: it stops on the way out (process_syscall_exit). */
    proc->sig_stop = sig;
    interrupt_sleep(proc);
}

/*
 * The default action of sig, which thread proc took: ignore, stop the
 * group or end it. Interrupts are off.
 */
static void default_action(process_t *proc, int sig)
{
    process_t *leader = G(proc);

    if (is_stop_signal(sig))
    {
        for_each_thread(t, leader)
            stop_thread(t, sig);
        return;
    }

    if (sig == SIGCHLD || sig == SIGURG || sig == SIGWINCH || sig == SIGCONT)
        return;

    terminate_group(leader, 0, sig);
}

/*
 * The thread that takes a signal sent to the whole process: the leader
 * if it is running and does not block sig, else the first such thread,
 * else (all block it) one in rt_sigtimedwait for it, or the first thread,
 * where it waits.
 */
static process_t *pick_thread(process_t *leader, int sig)
{
    process_t *first = 0, *waiter = 0;

    if (leader->state != PROCESS_EXITED && !(leader->sig_mask & sig_bit(sig)))
        return leader;

    for_each_thread(t, leader)
    {
        if (!(t->sig_mask & sig_bit(sig)))
            return t;

        if (!waiter && (t->sig_waitset & sig_bit(sig)))
            waiter = t;

        if (!first)
            first = t;
    }

    /* All block it: one waiting for it in rt_sigtimedwait takes it. */
    return waiter ? waiter : first;
}

/*
 * Sends sig to the live user process (group) of leader: to thread target,
 * or (target 0) to whichever thread pick_thread chooses. Interrupts are
 * off. SIGKILL ends the group and SIGCONT continues it whatever the
 * handlers say; otherwise a caught or blocked signal waits to be
 * delivered, an ignored one is dropped and the rest take their default
 * action now. Returns 0, or -EAGAIN if a real-time signal could not be
 * queued.
 */
static int deliver(process_t *leader, process_t *target, int sig, const sig_source_t *src)
{
    if (sig == 0 || !group_alive(leader))
        return 0;

    if (sig == SIGKILL)
    {
        terminate_group(leader, 0, SIGKILL);
        return 0;
    }

    sigact_t *act = &leader->sig_actions[sig];
    const uint32_t stops = sig_bit(SIGSTOP) | sig_bit(SIGTSTP) | sig_bit(SIGTTIN) | sig_bit(SIGTTOU);

    if (sig == SIGCONT)
    {
        int continued = 0;

        for_each_thread(t, leader)
        {
            t->sig_stop = 0;
            t->sig_pending &= ~stops;     /* a stop waiting behind a mask is cancelled */

            if (t->stopped)
            {
                t->stopped = 0;
                continued = 1;
            }
        }

        if (continued)
        {
            klog("[proc] pid %u continued\n", leader->pid);
            leader->cont_pending = 1;
            notify_parent(leader, CLD_CONTINUED, SIGCONT);
            scheduler_request_resched();
        }

        process_t *t = target ? target : pick_thread(leader, sig);

        if (t && (is_caught(act) || (t->sig_mask & sig_bit(sig))))
            return queue_signal(t, sig, src);

        return 0;
    }

    if (act->handler == HANDLER_IGN)
    {
        /* Ignored, unless blocked: the handler may change before it is unblocked (as Linux). */
        process_t *t = target ? target : pick_thread(leader, sig);

        return t && (t->sig_mask & sig_bit(sig)) ? queue_signal(t, sig, src) : 0;
    }

    /* A stop signal cancels a pending SIGCONT. */
    if (is_stop_signal(sig))
        for_each_thread(t, leader)
            t->sig_pending &= ~sig_bit(SIGCONT);

    process_t *t = target ? target : pick_thread(leader, sig);

    if (!t)
        return 0;

    if (is_caught(act) || (t->sig_mask & sig_bit(sig)))
        return queue_signal(t, sig, src);

    default_action(t, sig);
    return 0;
}

void process_fault_signal(process_t *proc, int sig, int code, uaddr_t addr)
{
    uint32_t flags = irq_save();
    const sigact_t *act = &G(proc)->sig_actions[sig];

    if (is_caught(act) && !(proc->sig_mask & sig_bit(sig)))
    {
        sig_source_t src = { code, 0, 0, addr, 0 };

        queue_signal(proc, sig, &src);
    }
    else
    {
        /* Ignored, blocked or not caught: a fault cannot be skipped, the process ends. */
        terminate_group(G(proc), 0, sig);
    }

    irq_restore(flags);
}

static int lowest_signal(ksigset_t set)
{
    uint32_t lo = (uint32_t)set, hi = (uint32_t)(set >> 32);

    return lo ? __builtin_ctz(lo) + 1 : hi ? __builtin_ctz(hi) + 33 : 0;
}

int process_next_signal(process_t *proc)
{
    return lowest_signal(proc->sig_pending & ~proc->sig_mask);
}

sig_source_t process_take_signal(process_t *proc, int sig)
{
    sig_source_t src = { SI_USER, 0, 0, 0, 0 };

    if (sig >= SIGRTMIN)
    {
        if (!sigq_take(proc, sig, &src))
            proc->sig_pending &= ~sig_bit(sig);

        return src;
    }

    proc->sig_pending &= ~sig_bit(sig);

    return proc->sig_info[sig];
}

static int is_fault_signal(int sig)
{
    return sig == SIGSEGV || sig == SIGBUS || sig == SIGILL || sig == SIGFPE || sig == SIGTRAP;
}

static void fill_siginfo_native(struct siginfo_n64 *info, int sig, const sig_source_t *src)
{
    memset(info, 0, sizeof(*info));
    info->signo = sig;
    info->code = src->code;

    if (sig == SIGCHLD && src->code > 0)
    {
        info->chld.pid = (int32_t)src->pid;
        info->chld.status = src->status;
    }
    else if (is_fault_signal(sig) && src->code > 0)
    {
        info->fault.addr = src->addr;
    }
    else
    {
        info->rt.pid = (int32_t)src->pid;
        info->rt.value = src->value;
    }
}

void process_fill_siginfo(user_siginfo_t *out, int native, int sig, const sig_source_t *src)
{
    siginfo_t *info = &out->ia32;

    if (native)
    {
        fill_siginfo_native(&out->native, sig, src);
        return;
    }

    memset(info, 0, sizeof(*info));
    info->si_signo = sig;
    info->si_code = src->code;

    if (sig == SIGCHLD && src->code > 0)
    {
        info->si_pid = (int)src->pid;
        info->si_status = src->status;
    }
    else if (is_fault_signal(sig) && src->code > 0)
    {
        info->si_addr = (__abi_uptr)src->addr;
    }
    else
    {
        info->si_pid = (int)src->pid;
        info->si_value.sival_int = (int)src->value;
    }
}

int process_take_signal_in(process_t *proc, ksigset_t set, user_siginfo_t *out)
{
    int sig = lowest_signal(proc->sig_pending & set);

    if (sig)
    {
        sig_source_t src = process_take_signal(proc, sig);

        process_fill_siginfo(out, process_is_native(proc), sig, &src);
    }

    return sig;
}

void process_discard_signal(process_t *proc, int sig)
{
    for_each_thread(t, G(proc))
    {
        t->sig_pending &= ~sig_bit(sig);

        if (sig >= SIGRTMIN)
            sigq_drop(t, sig);
    }
}

void process_default_signal(process_t *proc, int sig)
{
    default_action(proc, sig);
}

/* The live user process with process (or thread) id pid: its leader, or 0. */
static process_t *find_group(uint32_t pid)
{
    process_t *proc = process_find(pid);

    if (!proc || proc->state == PROCESS_UNUSED)
        return 0;

    proc = G(proc);

    return group_alive(proc) ? proc : 0;
}

int process_send_signal_code(int pid, int sig, int code)
{
    if (sig < 0 || sig >= NSIG)
        return -EINVAL;

    process_t *self = current_process;
    sig_source_t src = { code, code != SI_KERNEL && self && self->type == PROCESS_USER ? G(self)->pid : 0, 0, 0, 0 };
    uint32_t flags = irq_save();

    if (pid > 0)
    {
        process_t *leader = find_group((uint32_t)pid);
        int err = 0;

        if (!leader)
            err = -ESRCH;
        else if (leader->type != PROCESS_USER)
            err = -EPERM;
        else
            err = deliver(leader, 0, sig, &src);

        irq_restore(flags);
        return err;
    }

    uint32_t pgid = (uint32_t)-pid;

    if (pid == 0)
        pgid = self ? G(self)->pgid : 0;

    /* Collect first: ending a process changes the table. */
    uint32_t members[MAX_PROCESS];
    int count = 0;

    for (int i = 0; pgid && i < MAX_PROCESS; i++)
    {
        process_t *proc = &process_table[i];

        if (proc->state != PROCESS_UNUSED && G(proc) == proc && group_alive(proc) &&
            proc->type == PROCESS_USER && proc->pgid == pgid)
            members[count++] = proc->pid;
    }

    for (int i = 0; i < count; i++)
    {
        process_t *leader = find_group(members[i]);

        if (leader)
            deliver(leader, 0, sig, &src);
    }

    irq_restore(flags);

    return count ? 0 : -ESRCH;
}

int process_queue_signal(int tgid, int tid, int sig, const sig_source_t *src)
{
    if (sig < 0 || sig >= NSIG)
        return -EINVAL;

    uint32_t flags = irq_save();
    process_t *t = process_find((uint32_t)(tid ? tid : tgid));
    int err = 0;

    if (!t || t->state == PROCESS_UNUSED || (tid && t->state == PROCESS_EXITED) ||
        (tid && tgid > 0 && G(t)->pid != (uint32_t)tgid) || !group_alive(G(t)) ||
        (!tid && G(t) != t))
        err = -ESRCH;
    else if (t->type != PROCESS_USER)
        err = -EPERM;
    else
        err = deliver(G(t), tid ? t : 0, sig, src);

    irq_restore(flags);

    return err;
}

int process_send_thread_signal(int tgid, int tid, int sig)
{
    process_t *self = current_process;
    sig_source_t src = { SI_TKILL, self && self->type == PROCESS_USER ? G(self)->pid : 0, 0, 0, 0 };

    if (tid <= 0)
        return -EINVAL;

    return process_queue_signal(tgid, tid, sig, &src);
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

        if (proc->state == PROCESS_UNUSED || G(proc) != proc || !group_alive(proc) ||
            !proc->itimer_deadline || (int32_t)(now - proc->itimer_deadline) < 0)
            continue;

        proc->itimer_deadline = proc->itimer_interval ? now + proc->itimer_interval : 0;

        if (proc->itimer_deadline == 0 && proc->itimer_interval)
            proc->itimer_deadline = 1;

        sig_source_t src = { SI_KERNEL, 0, 0, 0, 0 };

        deliver(proc, 0, SIGALRM, &src);
    }
}

void process_syscall_exit(process_t *proc, registers_t *r, uint32_t nr, int may_restart)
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
         * process continues: back to the int 0x80 or syscall (2 bytes)
         * with the call number in eax. The argument registers are unchanged.
         */
        if (frame_syscall_result(r) == -EINTR && may_restart)
            frame_restart_syscall(r, nr);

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

            if (proc->state != PROCESS_UNUSED && G(proc) == proc && group_alive(proc) &&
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

        found = proc->state != PROCESS_UNUSED && G(proc) == proc && group_alive(proc) &&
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

    self = G(self);

    uint32_t flags = irq_save();
    process_t *proc = pid ? find_group(pid) : self;
    int result = -ESRCH;

    if (proc && proc->type == PROCESS_USER &&
        (proc == self || proc->parent == self))
    {
        proc->pgid = pgid ? pgid : proc->pid;
        result = 0;
    }

    irq_restore(flags);

    return result;
}

/* Moves proc's heap end to new_brk: maps zeroed pages or frees them. 0 or -errno. */
static int set_brk(process_t *proc, uaddr_t new_brk)
{
    uaddr_t old_brk = proc->brk;
    uaddr_t first = PAGE_ALIGN_UP(old_brk);

    if (new_brk > old_brk)
    {
        if (new_brk > vmm_layout(proc->page_directory)->mmap_base)
            return -ENOMEM;

        uaddr_t last = PAGE_ALIGN_UP(new_brk);

        /*
         * Refuse up front what cannot fit, instead of taking every free
         * frame (with interrupts off) only to give them all back.
         */
        if ((last - first) / PAGE_SIZE > pmm_free_frame_count())
            return -ENOMEM;

        /* The heap cannot grow into a mapping (mmap with an address hint, ld.so). */
        if (last > first && vmm_find_free(proc->page_directory, first, last, last - first) != first)
            return -ENOMEM;

        for (uaddr_t va = first; va < last; va += PAGE_SIZE)
        {
            phys_addr_t frame = (phys_addr_t)pmm_alloc_frame();

            if (frame)
            {
                memset((void *)P2V(frame), 0, PAGE_SIZE);

                if (vmm_map(proc->page_directory, va, frame,
                            PAGE_PRESENT | PAGE_WRITABLE | PAGE_USER) == 0)
                    continue;

                pmm_free_frame((void *)frame);
            }

            /* Out of memory: undo this call's pages. */
            for (uaddr_t undo = first; undo < va; undo += PAGE_SIZE)
                pmm_free_frame((void *)vmm_unmap(proc->page_directory, undo));

            return -ENOMEM;
        }
    }
    else if (new_brk < old_brk)
    {
        if (new_brk < proc->heap_start)
            return -EINVAL;

        for (uaddr_t va = PAGE_ALIGN_UP(new_brk); va < first; va += PAGE_SIZE)
        {
            phys_addr_t frame = vmm_unmap(proc->page_directory, va);

            if (frame)
                pmm_free_frame((void *)frame);
        }
    }

    proc->brk = new_brk;

    return 0;
}

uaddr_t process_brk(process_t *proc, uaddr_t addr)
{
    proc = G(proc);     /* one heap per process */

    if (addr >= proc->heap_start && addr <= vmm_layout(proc->page_directory)->mmap_base)
        set_brk(proc, addr);

    return proc->brk;
}

/*
 * proc is about to run (or its TLS just changed): its segment descriptors
 * go into the GDT, before the pop %gs on the way out of the trap reads
 * them; an x86-64 program has no descriptors but an FS and a GS base.
 */
static void load_tls(const process_t *proc)
{
    int user = proc->type == PROCESS_USER;

    gdt_load_tls(user && !process_is_native(proc) ? proc->tls : 0);

#ifdef __x86_64__
    if (user && process_is_native(proc))
        fsgs_load_bases(proc->fs_base, proc->gs_base);
#endif
}

int process_set_tls_base(process_t *proc, int gs, uaddr_t base)
{
    /* Anything else could be non-canonical, which the MSR refuses with #GP. */
    if (base >= vmm_layout(proc->page_directory)->end)
        return -EPERM;

    if (gs)
        proc->gs_base = base;
    else
        proc->fs_base = base;

    if (proc == current_process)
        load_tls(proc);

    return 0;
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
        load_tls(proc);

    return 0;
}

int process_get_thread_area(process_t *proc, struct user_desc *desc)
{
    int i = (int)desc->entry_number - GDT_TLS_FIRST;

    if (i < 0 || i >= GDT_TLS_COUNT)
        return -EINVAL;

    /* Linux's fill_user_desc: an empty entry reads back as the "empty" user_desc. */
    uint32_t lo = (uint32_t)proc->tls[i], hi = (uint32_t)(proc->tls[i] >> 32);
    uint32_t type = (hi >> 8) & 0x0F;
    uint32_t present = (hi >> 15) & 1;
    uint32_t avl = (hi >> 20) & 1, db = (hi >> 22) & 1, gran = (hi >> 23) & 1;

    desc->base_addr = (lo >> 16) | ((hi & 0xFF) << 16) | (hi & 0xFF000000);
    desc->limit = (lo & 0xFFFF) | (hi & 0x000F0000);
    desc->flags = (db ? USER_DESC_SEG_32BIT : 0) |
                  ((type >> 2) << 1) |
                  ((type & 2) ? 0 : USER_DESC_READ_EXEC_ONLY) |
                  (gran ? USER_DESC_LIMIT_IN_PAGES : 0) |
                  (present ? 0 : USER_DESC_SEG_NOT_PRESENT) |
                  (avl ? USER_DESC_USEABLE : 0);

    return 0;
}

void process_clear_tls(process_t *proc, registers_t *frame)
{
    for (int i = 0; i < GDT_TLS_COUNT; i++)
    {
        proc->tls[i] = 0;
        drop_selector(frame, i);
    }

    proc->fs_base = proc->gs_base = 0;
    proc->clear_child_tid = 0;

    if (proc == current_process)
        load_tls(proc);
}

void process_reset_signals(process_t *proc)
{
    proc->sig_restore_mask = 0;
    proc->ss_sp = proc->ss_size = proc->ss_flags = 0;
    proc = G(proc);

    for (int sig = 1; sig < NSIG; sig++)
    {
        sigact_t *act = &proc->sig_actions[sig];

        if (act->handler != HANDLER_IGN)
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

/*
 * The last thread of leader's group is gone: the process ends. Its
 * descriptors close, its children are orphaned and its parent learns
 * the status (exit_group's or the fatal signal's, else the leader's own).
 */
static void group_finish(process_t *leader)
{
    if (leader->group_exiting)
    {
        leader->exit_code = leader->group_term_sig ? 128 + leader->group_term_sig : leader->group_code;
        leader->term_sig = leader->group_term_sig;
    }

    int code = leader->exit_code;

    fd_close_all(leader);
    process_vfork_release(leader);
    leader->itimer_deadline = 0;
    leader->stopped = 0;

    klog("[proc] pid %u exited (code %d)\n", leader->pid, code);

    /*
     * Orphans have nobody to wait for them: reap them automatically. A
     * stopped orphan would never be continued (its shell is gone), so it
     * is hung up (SIGHUP), as in Unix.
     */
    for (int i = 0; i < MAX_PROCESS; i++)
    {
        process_t *child = &process_table[i];

        if (child->parent != leader || child->state == PROCESS_UNUSED)
            continue;

        child->parent = 0;

        if (child->stopped && group_alive(child))
            terminate_group(child, 0, SIGHUP);
    }

    /*
     * A parent that ignores SIGCHLD (or set SA_NOCLDWAIT) does not collect
     * exit codes: the child is reaped by itself, as in POSIX.
     */
    process_t *parent = leader->parent;

    if (parent && parent->type == PROCESS_USER &&
        (parent->sig_actions[SIGCHLD].handler == HANDLER_IGN ||
         (parent->sig_actions[SIGCHLD].flags & SA_NOCLDWAIT)))
    {
        leader->parent = 0;
        wait_queue_wake_all(&parent->child_wq);
    }
    else
    {
        notify_parent(leader, leader->term_sig ? CLD_KILLED : CLD_EXITED,
                      leader->term_sig ? leader->term_sig : (code & 0xFF));
    }
}

/*
 * One robust futex of thread proc that is going away (Linux's
 * handle_futex_death). pending: it came from list_op_pending, so the
 * thread may have died between taking the lock and listing it.
 */
static void robust_futex_died(process_t *proc, uaddr_t addr, int pi, int pending)
{
    pte_t *pd = proc->page_directory;
    uint32_t val;

    if ((addr & 3) || copy_from_user(pd, &val, addr, sizeof(val)) != 0)
        return;

    /* Died before storing its tid in a free lock: let a waiter try again. */
    if (pending && !pi && val == 0)
    {
        futex_wake(pd, addr, 1);
        return;
    }

    if ((val & FUTEX_TID_MASK) != proc->pid)
        return;

    uint32_t now = (val & FUTEX_WAITERS) | FUTEX_OWNER_DIED;

    if (copy_to_user(pd, addr, &now, sizeof(now)) != 0)
        return;

    if (!pi && (val & FUTEX_WAITERS))
        futex_wake(pd, addr, 1);
}

/* A pointer of proc's ABI (4 or 8 bytes) at user address addr. Returns 0, or -1. */
static int read_user_ptr(process_t *proc, uaddr_t addr, uaddr_t *out)
{
    *out = 0;       /* little endian: 4 bytes fill the low half */

    return copy_from_user(proc->page_directory, out, addr, process_is_native(proc) ? 8 : 4);
}

/* The thread's struct robust_list_head, i386 or x86-64. Returns 0, or -1. */
static int read_robust_head(process_t *proc, uaddr_t head, uaddr_t *next, uaddr_t *offset,
                            uaddr_t *pending)
{
    if (process_is_native(proc))
    {
        struct robust_list_head_n64 h;

        if (copy_from_user(proc->page_directory, &h, head, sizeof(h)) != 0)
            return -1;

        *next = (uaddr_t)h.next;
        *offset = (uaddr_t)h.futex_offset;
        *pending = (uaddr_t)h.list_op_pending;
        return 0;
    }

    struct { uint32_t next; int32_t offset; uint32_t pending; } h;

    if (copy_from_user(proc->page_directory, &h, head, sizeof(h)) != 0)
        return -1;

    *next = h.next;
    *offset = (uaddr_t)(intptr_t)h.offset;
    *pending = h.pending;
    return 0;
}

void process_exit_robust_list(process_t *proc)
{
    uaddr_t head = proc->robust_list;
    uaddr_t entry, offset, pending;

    proc->robust_list = 0;

    if (!head || proc->type != PROCESS_USER || !proc->page_directory ||
        read_robust_head(proc, head, &entry, &offset, &pending) != 0)
        return;

    /* Bounded, as on Linux: a list that loops back on itself somewhere else ends here. */
    for (int n = 0; entry != head && n < ROBUST_LIST_LIMIT; n++)
    {
        uaddr_t next;

        if (read_user_ptr(proc, entry & ~(uaddr_t)1, &next) != 0)
            break;

        /* The pending one is done below, once. */
        if (entry != pending)
            robust_futex_died(proc, (entry & ~(uaddr_t)1) + offset, entry & 1, 0);

        entry = next;
    }

    if (pending)
        robust_futex_died(proc, (pending & ~(uaddr_t)1) + offset, pending & 1, 1);
}

/* clear_child_tid: 0 there and one futex waiter woken (pthread_join). */
static void clear_tid(process_t *proc)
{
    uint32_t zero = 0;

    if (!proc->clear_child_tid || proc->type != PROCESS_USER || !proc->page_directory)
        return;

    if (copy_to_user(proc->page_directory, proc->clear_child_tid, &zero, sizeof(zero)) == 0)
        futex_wake(proc->page_directory, proc->clear_child_tid, 1);

    proc->clear_child_tid = 0;
}

void process_kill(process_t *proc, int code)
{
    if (!proc)
        return;

    if (proc->state == PROCESS_UNUSED || proc->state == PROCESS_EXITED)
        return;

    uint32_t flags = irq_save();
    process_t *leader = G(proc);

    wait_queue_cancel(proc);
    fpu_release(proc);
    process_exit_robust_list(proc);
    clear_tid(proc);
    sigq_drop(proc, 0);
    proc->sig_pending = 0;

    proc->state = PROCESS_EXITED;
    proc->exit_code = code;
    proc->stopped = 0;
    proc->sig_stop = 0;

    if (proc != leader)
        klog("[proc] thread %u of %u exited (code %d)\n", proc->pid, leader->pid, code);

    if (--leader->nr_threads == 0)
        group_finish(leader);
    else
        wait_queue_wake_all(&leader->child_wq);    /* exec waits for the other threads */

    if (proc == current_process)
        scheduler_request_resched();

    irq_restore(flags);
}

void process_exit_group(process_t *proc, int code)
{
    uint32_t flags = irq_save();

    terminate_group(G(proc), code & 0xFF, 0);

    irq_restore(flags);
}

int process_end_other_threads(process_t *proc)
{
    process_t *leader = G(proc);
    uint32_t flags = irq_save();

    for_each_thread(t, leader)
        if (t != proc)
            terminate(t, 128 + SIGKILL);

    while (leader->nr_threads > 1)
    {
        if (wait_queue_sleep(&leader->child_wq, 1) < 0)
        {
            irq_restore(flags);
            return -EINTR;
        }
    }

    irq_restore(flags);

    return 0;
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

        /*
         * A leader owns the address space: it goes when the group has
         * ended and none of its threads runs on it any more. Other
         * threads' slots just go.
         */
        int leader = G(proc) == proc;

        if (leader && (proc->nr_threads > 0 ||
                       (proc->page_directory && proc->page_directory == vmm_current_directory())))
            continue;

        scheduler_remove(proc);

        if (leader && proc->page_directory)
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
    load_tls(first);

    tss_set_kernel_stack((uintptr_t)(first->kernel_stack + PROCESS_STACK_SIZE));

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

    load_tls(next);

    tss_set_kernel_stack((uintptr_t)(next->kernel_stack + PROCESS_STACK_SIZE));

    return next->trapframe;
}
