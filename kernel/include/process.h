#ifndef PROCESS_H
#define PROCESS_H

#include <stdint.h>
#include "isr.h"
#include "wait.h"
#include "uapi/abi.h"
#include "abi64.h"
#include "fpu.h"
#include "gdt.h"
#include "paging.h"

#define MAX_PROCESS        32     /* slots: every thread takes one */
#define PROCESS_STACK_SIZE 16384
#define PROCESS_MAX_FD     16
#define PROCESS_NAME_LEN   16

struct file;

/* Where a pending signal came from (siginfo_t when it is delivered). */
typedef struct
{
    int code;           /* SI_USER, SI_KERNEL, CLD_*, SEGV_* ... */
    uint32_t pid;       /* sender, or the child for SIGCHLD */
    int status;         /* SIGCHLD: exit code or signal */
    uaddr_t addr;       /* faults: the address */
    uintptr_t value;    /* sigqueue(): si_value (an int or a pointer) */
} sig_source_t;

/* A queued real-time signal (a pool in kernel/process.c). */
typedef struct sigq
{
    struct sigq *next;
    int sig;
    sig_source_t src;
} sigq_t;

/* A signal set: bit n - 1 is signal n (1~64), as in the kernel's sigset_t. */
typedef uint64_t ksigset_t;

#define SIGBIT(sig) (1ull << ((sig) - 1))

/*
 * A signal's action, whichever ABI set it (struct k_sigaction of i386 or
 * x86-64 on the user side). handler: a user address, or HANDLER_DFL / _IGN.
 */
typedef struct
{
    uaddr_t handler;
    uint32_t flags;         /* SA_* */
    uaddr_t restorer;
    ksigset_t mask;
} sigact_t;

#define HANDLER_DFL ((uaddr_t)0)     /* SIG_DFL */
#define HANDLER_IGN ((uaddr_t)1)     /* SIG_IGN */

typedef enum
{
    PROCESS_UNUSED = 0,
    PROCESS_READY,
    PROCESS_RUNNING,
    PROCESS_BLOCKED,    /* sleeping until wakeup_tick */
    PROCESS_EXITED,     /* zombie: finished, slot not yet reaped */
    PROCESS_WAITING     /* sleeping on a wait queue */
} process_state_t;

typedef enum
{
    PROCESS_KERNEL = 0,
    PROCESS_USER
} process_type_t;

/*
 * Threads (clone with CLONE_THREAD): every thread has a slot of its own
 * (its pid is the thread id), and `group` points at the thread group's
 * leader, the slot of the first thread, whose pid is the process id
 * (getpid). A process with one thread is its own group.
 *
 * What the threads share is kept in the leader and used through G(p):
 * the address space (page_directory, the same in every thread), heap
 * break, descriptors, working directory and program path, signal
 * handlers, umask, the interval timer, process group, parent and
 * children. Each thread has its own kernel stack, registers, FPU, TLS
 * segments, signal mask and pending signals, and clear_child_tid.
 *
 * A thread that exits is reaped by itself. The leader's slot stays (as a
 * zombie if it exited first) until the last thread is gone: then the
 * group ends, its descriptors close and the parent hears about it.
 */
#define G(p) ((p)->group)

typedef struct process
{
    uint32_t pid;

    struct process *group;      /* the leader (itself for the leader) */
    /* Leader only: threads not yet exited, itself included; 0 = the group has ended. */
    int nr_threads;
    /* Leader only: the group is ending (exit_group, a fatal signal): its status. */
    int group_exiting;
    int group_code;
    int group_term_sig;

    char name[PROCESS_NAME_LEN];

    process_state_t state;
    process_type_t type;

    /*
     * The program is an x86-64 one (syscall instruction, 64-bit
     * structures); 0 = i386 (int 0x80; ia32 on the x86-64 kernel). Set by
     * exec, the same in every thread. Read it with process_is_native().
     */
    int native;

    /* Where the process resumes: the frame saved by its last trap. */
    registers_t *trapframe;

    uint8_t *kernel_stack;

    uint32_t wakeup_tick;

    int32_t exit_code;

    /* 0 = kernel directory (kernel threads) */
    pte_t *page_directory;

    /* User heap: [heap_start, brk) grows with sbrk(). */
    uaddr_t heap_start;
    uaddr_t brk;

    /* Creator that will collect the exit code; 0 = reaped automatically. */
    struct process *parent;

    /*
     * Process group (user processes; 0 for kernel threads). A new program
     * starts its own group (pgid = pid), fork() keeps the parent's. Ctrl+C
     * goes to the whole foreground group (process_set_foreground).
     */
    uint32_t pgid;

    /* Wait queue state (see wait.h). */
    wait_queue_t *waiting_on;
    struct process *wait_next;
    int wait_interruptible;
    /* wait_queue_sleep_timeout(): tick to give up at (0 = never). */
    uint32_t wait_deadline;
    int wait_timed_out;

    /*
     * vfork: the child (its leader) runs in the address space of the
     * calling thread, vfork_of, which sleeps on vfork_wq until the child
     * execs or ends (process_vfork_release) and clears vfork_child.
     */
    struct process *vfork_of;
    struct process *vfork_child;
    wait_queue_t vfork_wq;

    /* Woken when one of this process's children exits. */
    wait_queue_t child_wq;

    /* Set by a kill request; the process exits before returning to user mode. */
    int killed;
    /* Exit code for that exit: 128 + the signal (EXIT_KILLED, EXIT_PIPE, ...). */
    int kill_code;
    /* The signal that ended the process (wait status WTERM_STATUS), 0 = it exited. */
    int term_sig;

    /*
     * Signals (kernel/signal.c, abi.h). Bit n - 1 of a set is signal n.
     * A signal that is caught or blocked waits in sig_pending until it is
     * delivered on the way back to user mode (signal_deliver): a standard
     * one (1~31) once, with what sig_info says about it, a real-time one
     * (32~64) once per sending, each in sig_queue (oldest first).
     */
    sigact_t sig_actions[NSIG];
    ksigset_t sig_mask;
    ksigset_t sig_pending;
    sig_source_t sig_info[SIGRTMIN];
    sigq_t *sig_queue;

    /* rt_sigsuspend: the mask to put back once a handler has run. */
    ksigset_t sig_saved_mask;
    int sig_restore_mask;

    /* rt_sigtimedwait: the signals this thread waits for (they wake it though blocked). */
    ksigset_t sig_waitset;

    /* sigaltstack (per thread): ss_flags 0 = in use, SS_DISABLE = none; SS_AUTODISARM kept. */
    uaddr_t ss_sp;
    size_t ss_size;
    uint32_t ss_flags;

    /* ITIMER_REAL (setitimer, alarm): SIGALRM at tick itimer_deadline (0 = off), then every itimer_interval ticks. */
    uint32_t itimer_deadline;
    uint32_t itimer_interval;

    /* umask(): kept and returned; files have no permissions to apply it to. */
    uint32_t umask;

    /*
     * Job control (process_send_signal). A stop signal takes effect at once
     * if the process is in user mode; inside a system call it is kept in
     * sig_stop, interruptible sleeps end early (process_interrupted) and the
     * process stops on its way back to user mode, where a call that failed
     * with -EINTR is restarted later. A stopped process is not scheduled
     * until SIGCONT; its kernel state stays as it was (sleeping, ready).
     */
    int sig_stop;           /* stop signal not yet taken effect, 0 = none */
    int stopped;            /* frozen by stop_sig */
    int stop_sig;
    int stop_reported;      /* waitpid(WUNTRACED) has returned this stop */
    int cont_pending;       /* leader: continued, not yet returned by waitpid(WCONTINUED) */

    /* File descriptors (see file.h); closed when the process exits. */
    struct file *files[PROCESS_MAX_FD];
    uint8_t fd_flags[PROCESS_MAX_FD];  /* FD_CLOEXEC */

    /* Working directory: a normalized absolute path (see vfs_abspath). */
    char cwd[PATH_MAX];
    char exe[PATH_MAX];         /* absolute path of the program (/proc/self/exe), "" for kernel */
    uaddr_t arg_start, arg_end;    /* user addresses of the argv strings (/proc/<pid>/cmdline) */

    /*
     * x87/SSE registers while another process owns the FPU (fpu.h).
     * fpu_used = 0 until the first FPU instruction: it then starts clean.
     */
    uint8_t fpu_state[FPU_STATE_SIZE] __attribute__((aligned(16)));
    int fpu_used;

    /*
     * Thread-local storage segments from set_thread_area: GDT descriptors
     * for entries GDT_TLS_FIRST.., 0 = not present. Copied by fork,
     * cleared by exec, loaded into the GDT when the process runs.
     */
    uint64_t tls[GDT_TLS_COUNT];

    /*
     * The same for an x86-64 program: its FS and GS bases (arch_prctl,
     * CLONE_SETTLS), loaded when the process runs. Below the end of user space.
     */
    uint64_t fs_base, gs_base;

    /*
     * set_tid_address() / CLONE_CHILD_CLEARTID: when the thread exits, 0
     * is written there and one futex waiter on it is woken (pthread_join).
     */
    uaddr_t clear_child_tid;

    /* futex wait (kernel/futex.c): what this thread sleeps on, and FUTEX_WAIT_BITSET's bits. */
    const void *futex_space;
    uaddr_t futex_addr;
    uint32_t futex_bitset;

    /* set_robust_list(): the user address of the thread's robust_list_head, 0 = none. */
    uaddr_t robust_list;

} process_t;

/* Does proc use the x86-64 ABI? Never on the i386 kernel. */
static inline int process_is_native(const process_t *proc)
{
#ifdef __x86_64__
    return proc->native;
#else
    (void)proc;
    return 0;
#endif
}

process_t *process_create_kernel(void (*entry)(void));

/*
 * Creates a ring 3 process running in page_directory (ownership passes to
 * the process; it is destroyed when the process is reaped). native: it is
 * an x86-64 program.
 */
process_t *process_create_user(pte_t *page_directory,
                               uaddr_t entry, uaddr_t user_esp, int native);

/* Sets the name shown by ps (the last component of a path). */
void process_set_name(process_t *proc, const char *name);

/* The live (or zombie) process with this pid, or 0. */
process_t *process_find(uint32_t pid);

/*
 * fork(): copies the calling user process (address space, heap break,
 * descriptors). The child resumes from frame with eax = 0. Returns the
 * child's pid, or -ENOMEM / -EAGAIN (process table full).
 */
int process_fork(registers_t *frame);

/*
 * vfork(): the child borrows the caller's memory instead of copying it,
 * and the caller sleeps until the child has execed or ended (not
 * interruptible: a signal for the caller is handled after that).
 */
int process_vfork(registers_t *frame);

/*
 * proc's group execs or ends: if it runs in borrowed memory (vfork), gives
 * it back and wakes the owner. Returns whether it did; the caller must
 * then not destroy the address space.
 */
int process_vfork_release(process_t *proc);

/*
 * clone(): a new thread in the caller's group (CLONE_THREAD, which must
 * come with CLONE_VM, CLONE_SIGHAND, CLONE_FS and CLONE_FILES), or else
 * a new process like fork(), or like vfork() with CLONE_VM | CLONE_VFORK
 * (posix_spawn). CLONE_VM alone, without CLONE_THREAD, copies the memory.
 * stack: the child's esp (0 = the caller's). CLONE_SETTLS installs tls (i386)
 * or makes tls_base the FS base (x86-64; -EPERM if it is not a user address),
 * CLONE_PARENT_SETTID / CLONE_CHILD_SETTID store the new tid at ptid /
 * ctid, CLONE_CHILD_CLEARTID sets its clear_child_tid. Returns the new
 * thread / process id, or -errno.
 */
int process_clone(registers_t *frame, uint32_t flags, uaddr_t stack,
                  uaddr_t ptid, struct user_desc *tls, uaddr_t tls_base, uaddr_t ctid);

/*
 * exit_group(): every thread of the caller's group ends with code; the
 * caller too, on its way out of the system call.
 */
void process_exit_group(process_t *proc, int code);

/*
 * exec in a group with other threads: ends them all and waits until they
 * are gone. Returns 0, or -EINTR if the caller itself was killed meanwhile.
 */
int process_end_other_threads(process_t *proc);

/* tgkill / tkill: sig to thread tid (of group tgid unless tgid is 0). */
int process_send_thread_signal(int tgid, int tid, int sig);

/*
 * Waits for a child of the caller to exit (pid -1 = any child, < -1 = any
 * in group -pid, 0 = any in the caller's group), reaps it and stores its
 * Linux wait status in *status (if not 0): WEXIT_STATUS(code) or
 * WTERM_STATUS(sig). With WUNTRACED a child that has stopped also counts
 * (once per stop; *status = WSTOP_STATUS(sig), not reaped). Returns the
 * child's pid, 0 if WNOHANG is set and nothing has happened yet, -ECHILD
 * if there is no such child, or -EINTR if the caller is interrupted while
 * waiting.
 */
int process_waitpid(int pid, int *status, int options);

/* For waitid(), with WNOWAIT: children that ended do not count. */
#define WAIT_NOT_EXITED 0x100

/*
 * process_waitpid() on one child: returns its exit code (0~255, 128 + n
 * if signal n ended it), or -1. A child stopped meanwhile (Ctrl+Z) is
 * continued: the kernel shell has no jobs.
 */
int process_wait(process_t *child);

/*
 * A CPU exception in user mode raised signal sig (SIGSEGV, ...) for the
 * current process at addr: delivered to its handler on the way back to
 * user mode if it has one and does not block it, otherwise the process
 * ends as sig would (exit code 128 + sig).
 */
void process_fault_signal(process_t *proc, int sig, int code, uaddr_t addr);

/*
 * exec: handlers go back to SIG_DFL, except ignored signals (the mask
 * stays); the sigaltstack is gone.
 */
void process_reset_signals(process_t *proc);

/*
 * rt_sigqueueinfo / rt_tgsigqueueinfo: sig with the sender's siginfo
 * (code, pid, value) to process tgid (tid 0) or its thread tid. -EAGAIN
 * if a real-time signal cannot be queued, -ESRCH, -EINVAL.
 */
int process_queue_signal(int tgid, int tid, int sig, const sig_source_t *src);

/*
 * rt_sigtimedwait: takes the lowest signal of set pending on proc, as if
 * delivered (its siginfo in *out, in proc's ABI). Returns it, or 0 if none.
 * Interrupts off.
 */
int process_take_signal_in(process_t *proc, ksigset_t set, user_siginfo_t *out);

/* siginfo_t for a signal taken from the pending set (native: the x86-64 one). */
void process_fill_siginfo(user_siginfo_t *info, int native, int sig, const sig_source_t *src);

/* Drops sig from every thread of proc's group (now ignored). Interrupts off. */
void process_discard_signal(process_t *proc, int sig);

/*
 * A thread exits or execs: its robust futexes (set_robust_list) are
 * marked FUTEX_OWNER_DIED and a waiter on each is woken.
 */
void process_exit_robust_list(process_t *proc);

/* The lowest pending signal proc does not block (what it gets next), 0 if none. */
int process_next_signal(process_t *proc);

/*
 * Takes signal sig off proc's pending set and returns where it came from.
 * Interrupts off.
 */
sig_source_t process_take_signal(process_t *proc, int sig);

/*
 * The default action of sig for proc, now: nothing, stop or end. proc is
 * the current process, on its way back to user mode. Interrupts off.
 */
void process_default_signal(process_t *proc, int sig);

/* Sends sig with si_code code (SI_USER, SI_TKILL, SI_KERNEL); like process_send_signal. */
int process_send_signal_code(int pid, int sig, int code);

/* Timer IRQ: sends SIGALRM to processes whose ITIMER_REAL ran out. */
void process_check_itimers(uint32_t now);

/*
 * kill(pid, sig): sends sig to user process pid, to every user process of
 * group -pid (pid < 0) or of the caller's group (pid 0). sig 0 only checks
 * that the target exists. Each signal has its default action (abi.h):
 * ending the process (a process inside a system call finishes or abandons
 * it first: interruptible sleeps are woken), stopping it, continuing it
 * (SIGCONT) or nothing. Safe from IRQs. Returns 0, -EINVAL for a bad
 * signal, -ESRCH if there is no such process, or -EPERM for a kernel
 * thread.
 */
int process_send_signal(int pid, int sig);

/* process_send_signal(pid, SIGKILL): the kernel shell's kill. */
int process_signal_kill(uint32_t pid);

/* An interruptible sleep of proc must end: it was killed or is to stop. */
int process_interrupted(process_t *proc);

/*
 * End of a system call from user mode (syscall_handler): a process killed
 * meanwhile exits, one with a stop pending stops. nr is the call number;
 * a call that failed with -EINTR because of the stop runs again when the
 * process continues, if may_restart (not sigreturn, whose result is the
 * interrupted code's).
 */
void process_syscall_exit(process_t *proc, registers_t *r, uint32_t nr, int may_restart);

/*
 * The process group that owns the console (the job the shell is running),
 * 0 = none. process_signal_foreground() (Ctrl+C / Ctrl+Z / Ctrl+\, safe
 * from IRQs) sends sig to every user process in it and returns how many;
 * with none, the key is delivered as a key.
 */
void process_set_foreground(uint32_t pgid);
uint32_t process_get_foreground(void);
int process_signal_foreground(int sig);

/*
 * setpgid(): moves pid (0 = the caller) into group pgid (0 = its own pid).
 * Only the caller itself or one of its children. Returns 0 or -ESRCH.
 */
int process_setpgid(uint32_t pid, uint32_t pgid);

/* Is some live user process in group pgid? */
int process_group_exists(uint32_t pgid);

/*
 * brk(): moves proc's heap end to addr, mapping zeroed pages or freeing
 * them. Returns the end after the call: addr if it moved, the old end if
 * addr is out of range (below the heap start, into the stack area) or
 * memory ran out. addr 0 just reads it.
 */
uaddr_t process_brk(process_t *proc, uaddr_t addr);

/*
 * set_thread_area(): installs desc as one of proc's TLS segments
 * (entry_number -1 = the first free one, written back to desc). frame
 * is proc's trap frame: a selector it holds for an entry being cleared
 * is reset to 0. Returns 0 or -errno.
 */
int process_set_thread_area(process_t *proc, registers_t *frame, struct user_desc *desc);

/* get_thread_area(): desc->entry_number's TLS segment of proc. 0 or -EINVAL. */
int process_get_thread_area(process_t *proc, struct user_desc *desc);

/*
 * arch_prctl(ARCH_SET_FS / ARCH_SET_GS): the FS or GS base of proc, an
 * x86-64 process. -EPERM unless base is a user address.
 */
int process_set_tls_base(process_t *proc, int gs, uaddr_t base);

/* A new program image starts without TLS segments or bases (exec). */
void process_clear_tls(process_t *proc, registers_t *frame);

process_t *process_current(void);

void process_set_current(process_t *proc);

/*
 * Switches away from the current process right now, through the syscall
 * gate. Set the process state first: RUNNING/READY yields the CPU,
 * BLOCKED/WAITING sleeps until something makes it READY again.
 */
void process_block(void);

/* Gives the CPU to the next ready process. */
void process_yield(void);

/* Terminates the calling process. Never returns. */
void process_exit(int code) __attribute__((noreturn));

/*
 * Marks proc as exited (zombie). If proc is the current process, a
 * reschedule is requested; the caller must return to the trap path.
 */
void process_kill(process_t *proc, int code);

/* Frees every exited process slot that is no longer running. */
void process_reap(void);

/* Returns the process in table slot i (any state), or 0 if out of range. */
process_t *process_get_slot(int i);

const char *process_state_name(process_state_t state);

void process_sleep(uint32_t ticks);

registers_t *process_reschedule_from_trap(registers_t *frame);

void process_start(process_t *first) __attribute__((noreturn));

#endif
