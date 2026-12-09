#ifndef _SIGNAL_H
#define _SIGNAL_H

#include <unistd.h>     /* kill(), pid_t; SIG*, SA_*, siginfo_t come from abi.h */

/*
 * Each signal has a default action (abi.h): end the process (the wait
 * status says by signal n; exit code 128 + n, sys/wait.h WEXITCODE), stop
 * it, continue it (SIGCONT) or nothing (SIGCHLD, SIGURG, SIGWINCH).
 * sigaction() can catch it with a handler or ignore it instead (not
 * SIGKILL, SIGSTOP), and sigprocmask() can hold it back until unblocked.
 */

typedef void (*sighandler_t)(int);

#define SIG_ERR ((sighandler_t)-1)

/* Signals 1~64, bit n - 1 for signal n (the kernel's layout). */
typedef struct
{
    unsigned long __bits[2];
} sigset_t;

struct sigaction
{
    union
    {
        void (*sa_handler)(int);
        void (*sa_sigaction)(int, siginfo_t *, void *);     /* with SA_SIGINFO */
    } __sa_handler;
    sigset_t sa_mask;           /* also blocked while the handler runs */
    int sa_flags;               /* SA_* */
    void (*sa_restorer)(void);  /* set by sigaction() */
};

#define sa_handler   __sa_handler.sa_handler
#define sa_sigaction __sa_handler.sa_sigaction

/* Sets (act) and/or reads (old) what sig does. -1 with EINVAL for SIGKILL / SIGSTOP. */
int sigaction(int sig, const struct sigaction *act, struct sigaction *old);

/* sigaction with SA_RESTART and an empty mask; returns the old handler or SIG_ERR. */
sighandler_t signal(int sig, sighandler_t handler);

/* how: SIG_BLOCK, SIG_UNBLOCK, SIG_SETMASK. Blocked signals wait until unblocked. */
int sigprocmask(int how, const sigset_t *set, sigset_t *old);

/* Sleeps with mask set until a handler has run; always -1 with EINTR. */
int sigsuspend(const sigset_t *mask);

/* Blocked signals waiting to be delivered. */
int sigpending(sigset_t *set);

int sigemptyset(sigset_t *set);
int sigfillset(sigset_t *set);
int sigaddset(sigset_t *set, int sig);
int sigdelset(sigset_t *set, int sig);
int sigismember(const sigset_t *set, int sig);

/* kill(getpid(), sig) */
int raise(int sig);

/* "Interrupt", "Stopped", ...; "Unknown signal" out of range. */
char *strsignal(int sig);

/* RoxyOS: the name without "SIG" ("INT", "TSTP"), or NULL out of range. */
const char *signal_name(int sig);

/* RoxyOS: the number of "INT", "SIGINT" or "2" (any case), or -1. */
int signal_number(const char *name);

#endif
