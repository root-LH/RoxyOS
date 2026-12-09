#include <signal.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include <errno.h>

/* Signal names and descriptions (Linux numbering, abi.h). */

static const char *const names[NSIG] =
{
    0, "HUP", "INT", "QUIT", "ILL", "TRAP", "ABRT", "BUS", "FPE", "KILL",
    "USR1", "SEGV", "USR2", "PIPE", "ALRM", "TERM", "STKFLT", "CHLD", "CONT",
    "STOP", "TSTP", "TTIN", "TTOU", "URG", "XCPU", "XFSZ", "VTALRM", "PROF",
    "WINCH", "IO", "PWR", "SYS",
};

static const char *const descriptions[NSIG] =
{
    0, "Hangup", "Interrupt", "Quit", "Illegal instruction", "Trace/breakpoint trap",
    "Aborted", "Bus error", "Floating point exception", "Killed",
    "User defined signal 1", "Segmentation fault", "User defined signal 2",
    "Broken pipe", "Alarm clock", "Terminated", "Stack fault", "Child exited",
    "Continued", "Stopped (signal)", "Stopped", "Stopped (tty input)",
    "Stopped (tty output)", "Urgent I/O condition", "CPU time limit exceeded",
    "File size limit exceeded", "Virtual timer expired", "Profiling timer expired",
    "Window changed", "I/O possible", "Power failure", "Bad system call",
};

int raise(int sig)
{
    return kill(getpid(), sig);
}

char *strsignal(int sig)
{
    if (sig <= 0 || sig >= NSIG)
        return (char *)"Unknown signal";

    return (char *)descriptions[sig];
}

const char *signal_name(int sig)
{
    return sig > 0 && sig < NSIG ? names[sig] : 0;
}

int signal_number(const char *name)
{
    if (isdigit((unsigned char)name[0]))
    {
        char *end;
        long n = strtol(name, &end, 10);

        return *end == '\0' && n >= 0 && n < NSIG ? (int)n : -1;
    }

    if (strncasecmp(name, "SIG", 3) == 0)
        name += 3;

    for (int i = 1; i < NSIG; i++)
    {
        if (strcasecmp(name, names[i]) == 0)
            return i;
    }

    return -1;
}

/* ---- sigaction and the signal mask (rt_* system calls, abi.h) ---- */

long __syscall4(long nr, long a, long b, long c, long d);
void __sig_restore(void);
void __sig_restore_rt(void);

static int result(long r)
{
    if (r < 0 && r >= -ERRNO_MAX)
    {
        errno = (int)-r;
        return -1;
    }

    return (int)r;
}

int sigaction(int sig, const struct sigaction *act, struct sigaction *old)
{
    struct k_sigaction kact, kold;

    if (act)
    {
        memset(&kact, 0, sizeof(kact));
        kact.handler = act->sa_handler;
        kact.flags = (unsigned long)act->sa_flags | SA_RESTORER;
        kact.restorer = (act->sa_flags & SA_SIGINFO) ? __sig_restore_rt : __sig_restore;
        kact.mask[0] = act->sa_mask.__bits[0];
        kact.mask[1] = act->sa_mask.__bits[1];
    }

    if (result(__syscall4(SYS_RT_SIGACTION, sig, act ? (long)&kact : 0,
                          old ? (long)&kold : 0, KSIGSET_SIZE)) < 0)
        return -1;

    if (old)
    {
        memset(old, 0, sizeof(*old));
        old->sa_handler = kold.handler;
        old->sa_flags = (int)(kold.flags & ~SA_RESTORER);
        old->sa_mask.__bits[0] = kold.mask[0];
        old->sa_mask.__bits[1] = kold.mask[1];
        old->sa_restorer = kold.restorer;
    }

    return 0;
}

sighandler_t signal(int sig, sighandler_t handler)
{
    struct sigaction act, old;

    memset(&act, 0, sizeof(act));
    act.sa_handler = handler;
    act.sa_flags = SA_RESTART;

    return sigaction(sig, &act, &old) == 0 ? old.sa_handler : SIG_ERR;
}

int sigprocmask(int how, const sigset_t *set, sigset_t *old)
{
    return result(__syscall4(SYS_RT_SIGPROCMASK, how, (long)set, (long)old, KSIGSET_SIZE));
}

int sigsuspend(const sigset_t *mask)
{
    return result(__syscall4(SYS_RT_SIGSUSPEND, (long)mask, KSIGSET_SIZE, 0, 0));
}

int sigpending(sigset_t *set)
{
    return result(__syscall4(SYS_RT_SIGPENDING, (long)set, KSIGSET_SIZE, 0, 0));
}

int sigemptyset(sigset_t *set)
{
    set->__bits[0] = set->__bits[1] = 0;
    return 0;
}

int sigfillset(sigset_t *set)
{
    set->__bits[0] = set->__bits[1] = ~0ul;
    return 0;
}

static int bad_signal(int sig)
{
    if (sig >= 1 && sig <= 64)
        return 0;

    errno = EINVAL;
    return 1;
}

int sigaddset(sigset_t *set, int sig)
{
    if (bad_signal(sig))
        return -1;

    set->__bits[(sig - 1) / 32] |= 1ul << ((sig - 1) % 32);
    return 0;
}

int sigdelset(sigset_t *set, int sig)
{
    if (bad_signal(sig))
        return -1;

    set->__bits[(sig - 1) / 32] &= ~(1ul << ((sig - 1) % 32));
    return 0;
}

int sigismember(const sigset_t *set, int sig)
{
    if (bad_signal(sig))
        return -1;

    return (set->__bits[(sig - 1) / 32] >> ((sig - 1) % 32)) & 1;
}
