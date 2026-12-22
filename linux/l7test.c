#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include "arch.h"

#define SELF LINUX_DIR "/l7test"

/*
 * L7: the small things left. sigaltstack (SA_ONSTACK, a stack overflow
 * caught on it, SS_AUTODISARM), real-time signals that queue with their
 * value (sigqueue) and come in order, rt_sigtimedwait (sigwaitinfo,
 * timeouts, a thread waiting for a process signal), pthread_cancel (musl's
 * SIGCANCEL), get_thread_area, waitpid(WCONTINUED), robust mutexes of a
 * thread that died, FUTEX_WAKE_OP and bitsets, and /proc/self/fd, cwd,
 * maps.
 */

static int failures;

static void check(const char *what, int ok)
{
    printf("%-52s %s\n", what, ok ? "ok" : "FAIL");
    fflush(stdout);
    failures += !ok;
}

static long now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void sleep_ms(long ms)
{
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000 };

    nanosleep(&ts, 0);
}

/* ---- sigaltstack ---- */

static char altstack[SIGSTKSZ];
static volatile int on_alt, alt_flags, alt_perm, alt_disarmed;

static int in_altstack(const void *p)
{
    return (const char *)p >= altstack && (const char *)p < altstack + sizeof(altstack);
}

static void alt_handler(int sig)
{
    volatile int local;
    stack_t ss, now;

    (void)sig;
    on_alt = in_altstack((const void *)&local);
    sigaltstack(0, &now);
    alt_flags = now.ss_flags;

    /* Not while we are on it. */
    memset(&ss, 0, sizeof(ss));
    ss.ss_flags = SS_DISABLE;
    errno = 0;
    alt_perm = sigaltstack(&ss, 0) == -1 && errno == EPERM;
}

static void autodisarm_handler(int sig, siginfo_t *si, void *uc)
{
    volatile int local;
    stack_t now;

    (void)sig;
    (void)si;
    (void)uc;
    on_alt = in_altstack((const void *)&local);
    sigaltstack(0, &now);
    alt_disarmed = now.ss_flags == SS_DISABLE;
}

static void segv_on_altstack(int sig)
{
    volatile int local;

    (void)sig;
    _exit(in_altstack((const void *)&local) ? 42 : 43);
}

/* Far deeper than the 8 MB stack can go. */
static int recurse(volatile char *prev, int depth)
{
    volatile char pad[4096];

    if (depth > 100000)
        return 0;

    pad[0] = prev ? prev[0] + 1 : 0;
    return recurse(pad, depth + 1) + pad[1];
}

static void altstacks(void)
{
    stack_t ss, old;
    struct sigaction sa;

    check("sigaltstack: none at first", sigaltstack(0, &old) == 0 && old.ss_flags == SS_DISABLE);

    ss.ss_sp = altstack;
    ss.ss_size = 1024;
    ss.ss_flags = 0;
    errno = 0;
    check("sigaltstack: too small -> ENOMEM", sigaltstack(&ss, 0) == -1 && errno == ENOMEM);
    ss.ss_size = sizeof(altstack);
    ss.ss_flags = 12345;
    errno = 0;
    check("sigaltstack: bad flags -> EINVAL", sigaltstack(&ss, 0) == -1 && errno == EINVAL);
    ss.ss_flags = 0;
    check("sigaltstack: set", sigaltstack(&ss, 0) == 0);
    check("sigaltstack: read back", sigaltstack(0, &old) == 0 && old.ss_sp == altstack &&
          old.ss_size == sizeof(altstack) && old.ss_flags == 0);

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = alt_handler;
    sa.sa_flags = SA_ONSTACK;
    sigaction(SIGUSR1, &sa, 0);
    raise(SIGUSR1);
    check("SA_ONSTACK handler runs on the alternate stack", on_alt);
    check("  sigaltstack in it says SS_ONSTACK", alt_flags == SS_ONSTACK);
    check("  and it cannot be changed there (EPERM)", alt_perm);

    sa.sa_flags = 0;
    sigaction(SIGUSR1, &sa, 0);
    on_alt = 1;
    raise(SIGUSR1);
    check("without SA_ONSTACK: the normal stack", !on_alt);

    ss.ss_flags = SS_AUTODISARM;
    sigaltstack(&ss, 0);
    sa.sa_sigaction = autodisarm_handler;
    sa.sa_flags = SA_ONSTACK | SA_SIGINFO;     /* only an rt frame disarms (Linux) */
    sigaction(SIGUSR1, &sa, 0);
    raise(SIGUSR1);
    check("SS_AUTODISARM: disabled while the handler runs", on_alt && alt_disarmed);
    check("  and back after it", sigaltstack(0, &old) == 0 && old.ss_sp == altstack &&
          (old.ss_flags & ~SS_AUTODISARM) == 0);

    signal(SIGUSR1, SIG_DFL);
    ss.ss_flags = SS_DISABLE;
    check("sigaltstack: disable", sigaltstack(&ss, 0) == 0 && sigaltstack(0, &old) == 0 &&
          old.ss_flags == SS_DISABLE);

    /* The classic use: a stack overflow's SIGSEGV can only be handled on another stack. */
    pid_t pid = fork();

    if (pid == 0)
    {
        ss.ss_sp = altstack;
        ss.ss_size = sizeof(altstack);
        ss.ss_flags = 0;
        sigaltstack(&ss, 0);
        sa.sa_handler = segv_on_altstack;
        sa.sa_flags = SA_ONSTACK;
        sigaction(SIGSEGV, &sa, 0);
        recurse(0, 0);
        _exit(1);
    }

    int status = 0;

    waitpid(pid, &status, 0);
    check("stack overflow: SIGSEGV handled on the altstack", WIFEXITED(status) && WEXITSTATUS(status) == 42);

    /* fork keeps it, exec drops it: checked in a child that execs us. */
}

/* ---- real-time signals ---- */

static volatile int got[16], got_value[16], got_code[16], ngot;

static void rt_handler(int sig, siginfo_t *si, void *uc)
{
    (void)uc;

    if (ngot < 16)
    {
        got[ngot] = sig;
        got_value[ngot] = si->si_value.sival_int;
        got_code[ngot] = si->si_code;
        ngot++;
    }
}

static void realtime(void)
{
    int r1 = SIGRTMIN + 1, r2 = SIGRTMIN + 2;
    struct sigaction sa;
    sigset_t set, old;

    check("SIGRTMIN/SIGRTMAX (musl keeps 32~34)", SIGRTMIN == 35 && SIGRTMAX == 64);

    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = rt_handler;
    sa.sa_flags = SA_SIGINFO;
    sigfillset(&sa.sa_mask);    /* one at a time: a tick inside a handler would nest the next one */
    sigaction(r1, &sa, 0);
    sigaction(r2, &sa, 0);
    sigaction(SIGUSR2, &sa, 0);

    sigemptyset(&set);
    sigaddset(&set, r1);
    sigaddset(&set, r2);
    sigaddset(&set, SIGUSR2);
    sigprocmask(SIG_BLOCK, &set, &old);

    union sigval v;
    int ok = 1;

    for (int i = 1; i <= 3; i++)
    {
        v.sival_int = 100 + i;
        ok &= sigqueue(getpid(), r2, v) == 0;
    }

    v.sival_int = 7;
    ok &= sigqueue(getpid(), r1, v) == 0;
    kill(getpid(), SIGUSR2);
    kill(getpid(), SIGUSR2);
    check("sigqueue x4 while blocked", ok);

    sigset_t pending;

    sigpending(&pending);
    check("sigpending shows them", sigismember(&pending, r1) && sigismember(&pending, r2) &&
          sigismember(&pending, SIGUSR2));

    ngot = 0;
    sigprocmask(SIG_SETMASK, &old, 0);

    check("unblocked: 5 handlers (SIGUSR2 once, r2 three times)", ngot == 5);
    check("  in order: SIGUSR2, then RTMIN+1, then RTMIN+2s",
          got[0] == SIGUSR2 && got[1] == r1 && got[2] == r2 && got[3] == r2 && got[4] == r2);
    check("  values kept and in order (7, 101, 102, 103)",
          got_value[1] == 7 && got_value[2] == 101 && got_value[3] == 102 && got_value[4] == 103);
    check("  si_code SI_QUEUE / SI_USER", got_code[1] == SI_QUEUE && got_code[0] == SI_USER);

    /* The default action of a real-time signal ends the process. */
    pid_t pid = fork();

    if (pid == 0)
    {
        pause();
        _exit(0);
    }

    sleep_ms(20);
    kill(pid, SIGRTMIN + 3);

    int status = 0;

    waitpid(pid, &status, 0);
    check("RT signal default action: terminate", WIFSIGNALED(status) && WTERMSIG(status) == SIGRTMIN + 3);

    /* The queue has a limit: then EAGAIN; ignoring the signal empties it. */
    pid = fork();

    if (pid == 0)
    {
        int s = SIGRTMIN + 4, n = 0;

        sigemptyset(&set);
        sigaddset(&set, s);
        sigprocmask(SIG_BLOCK, &set, 0);

        while (n < 1000 && sigqueue(getpid(), s, v) == 0)
            n++;

        int full = n > 10 && n < 1000 && errno == EAGAIN;

        signal(s, SIG_IGN);
        int again = sigqueue(getpid(), s, v) == 0;

        _exit(full && again ? 0 : 1);
    }

    waitpid(pid, &status, 0);
    check("RT queue full -> EAGAIN, SIG_IGN drops the queue", WIFEXITED(status) && WEXITSTATUS(status) == 0);

    /* A process may not pose as kill() or the kernel to another process. */
    siginfo_t si;

    memset(&si, 0, sizeof(si));
    si.si_code = SI_USER;
    errno = 0;
    check("rt_sigqueueinfo with si_code >= 0 to another -> EPERM",
          syscall(SYS_rt_sigqueueinfo, getppid(), SIGRTMIN + 5, &si) == -1 && errno == EPERM);

    signal(r1, SIG_DFL);
    signal(r2, SIG_DFL);
    signal(SIGUSR2, SIG_DFL);
}

/* ---- rt_sigtimedwait ---- */

static volatile int alarm_hit;

static void on_alarm(int sig)
{
    (void)sig;
    alarm_hit = 1;
}

static sigset_t waitset;
static volatile int waiter_sig, waiter_tid_ok;

static void *sigwait_thread(void *arg)
{
    int sig = 0;

    (void)arg;

    if (sigwait(&waitset, &sig) == 0)
        waiter_sig = sig;

    return 0;
}

static void timedwait(void)
{
    sigset_t set, old;
    siginfo_t si;
    struct timespec ts;

    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigaddset(&set, SIGRTMIN + 6);
    sigprocmask(SIG_BLOCK, &set, &old);

    kill(getpid(), SIGUSR1);
    memset(&si, 0, sizeof(si));
    ts.tv_sec = 0;
    ts.tv_nsec = 0;
    check("sigtimedwait: a pending one is taken", sigtimedwait(&set, &si, &ts) == SIGUSR1 &&
          si.si_signo == SIGUSR1 && si.si_code == SI_USER && si.si_pid == getpid());

    sigset_t pending;

    sigpending(&pending);
    check("  and no longer pending", !sigismember(&pending, SIGUSR1));

    errno = 0;
    long t0 = now_ms();
    check("zero timeout, nothing pending -> EAGAIN at once",
          sigtimedwait(&set, &si, &ts) == -1 && errno == EAGAIN && now_ms() - t0 < 20);

    ts.tv_nsec = 80 * 1000000;
    t0 = now_ms();
    errno = 0;
    int r = sigtimedwait(&set, &si, &ts);
    long took = now_ms() - t0;
    check("80 ms timeout -> EAGAIN after it", r == -1 && errno == EAGAIN && took >= 70 && took < 500);

    /* A child queues a value while we wait. */
    pid_t parent = getpid();
    pid_t pid = fork();

    if (pid == 0)
    {
        union sigval v = { .sival_int = 77 };

        sleep_ms(50);
        sigqueue(parent, SIGRTMIN + 6, v);
        _exit(0);
    }

    memset(&si, 0, sizeof(si));
    r = sigwaitinfo(&set, &si);
    check("sigwaitinfo: a value from another process", r == SIGRTMIN + 6 && si.si_value.sival_int == 77 &&
          si.si_code == SI_QUEUE && si.si_pid == pid);
    waitpid(pid, 0, 0);

    /* A caught signal that is not in the set: EINTR (musl's wrapper retries, so the raw call). */
    signal(SIGALRM, on_alarm);
    alarm_hit = 0;
    ualarm(50000, 0);
    errno = 0;
    r = (int)syscall(SYS_rt_sigtimedwait, &set, 0, 0, 8);
    check("interrupted by another handler -> EINTR", r == -1 && errno == EINTR && alarm_hit);
    signal(SIGALRM, SIG_DFL);

    /* All threads block SIGUSR2; a process signal goes to the one in sigwait. */
    sigemptyset(&waitset);
    sigaddset(&waitset, SIGUSR2);
    sigprocmask(SIG_BLOCK, &waitset, 0);

    pthread_t th;

    waiter_sig = 0;
    pthread_create(&th, 0, sigwait_thread, 0);
    sleep_ms(50);
    kill(getpid(), SIGUSR2);
    pthread_join(th, 0);
    check("a thread in sigwait takes a process signal", waiter_sig == SIGUSR2);

    sigprocmask(SIG_SETMASK, &old, 0);
}

/* ---- pthread_cancel (SIGCANCEL = 33) ---- */

static int cancel_pipe[2];

static void *sleeper(void *arg)
{
    (void)arg;
    sleep(10);
    return (void *)1;
}

static void *reader(void *arg)
{
    char c;

    (void)arg;
    read(cancel_pipe[0], &c, 1);
    return (void *)1;
}

static void cancellation(void)
{
    pthread_t th;
    void *ret = 0;
    long t0 = now_ms();

    pthread_create(&th, 0, sleeper, 0);
    sleep_ms(30);
    check("pthread_cancel a thread in sleep()", pthread_cancel(th) == 0 && pthread_join(th, &ret) == 0 &&
          ret == PTHREAD_CANCELED && now_ms() - t0 < 2000);

    pipe(cancel_pipe);
    t0 = now_ms();
    pthread_create(&th, 0, reader, 0);
    sleep_ms(30);
    check("pthread_cancel a thread in read()", pthread_cancel(th) == 0 && pthread_join(th, &ret) == 0 &&
          ret == PTHREAD_CANCELED && now_ms() - t0 < 2000);
    close(cancel_pipe[0]);
    close(cancel_pipe[1]);
}

/* ---- get_thread_area (i386 only: x86-64 has the FS base, see x86_64/abitest.c) ---- */

#ifndef __x86_64__

struct user_desc
{
    unsigned int entry_number;
    unsigned int base_addr;
    unsigned int limit;
    unsigned int seg_32bit:1, contents:2, read_exec_only:1, limit_in_pages:1,
                 seg_not_present:1, useable:1;
};

static void thread_area(void)
{
    unsigned int gs;
    struct user_desc d;

    __asm__ volatile("mov %%gs, %0" : "=r"(gs));

    memset(&d, 0, sizeof(d));
    d.entry_number = gs >> 3;
    check("get_thread_area(%gs entry)", syscall(SYS_get_thread_area, &d) == 0);
    check("  base is the thread pointer", d.base_addr == (unsigned int)(uintptr_t)pthread_self());
    check("  32-bit, limit 0xFFFFF pages, writable data", d.seg_32bit && d.limit_in_pages &&
          d.limit == 0xFFFFF && !d.read_exec_only && d.contents == 0 && !d.seg_not_present);

    memset(&d, 0, sizeof(d));
    d.entry_number = 8;
    check("  a free entry reads back empty", syscall(SYS_get_thread_area, &d) == 0 &&
          d.base_addr == 0 && d.read_exec_only && d.seg_not_present);

    d.entry_number = 3;
    errno = 0;
    check("  entry 3 -> EINVAL", syscall(SYS_get_thread_area, &d) == -1 && errno == EINVAL);
}

#endif

/* ---- waitpid(WCONTINUED) ---- */

static void continued(void)
{
    pid_t pid = fork();
    int status = 0;

    if (pid == 0)
    {
        for (;;)
            pause();
    }

    sleep_ms(20);
    kill(pid, SIGSTOP);
    check("WUNTRACED sees the stop", waitpid(pid, &status, WUNTRACED) == pid && WIFSTOPPED(status));
    check("WCONTINUED: nothing yet", waitpid(pid, &status, WCONTINUED | WNOHANG) == 0);
    kill(pid, SIGCONT);
    status = 0;
    check("WCONTINUED reports the continue", waitpid(pid, &status, WCONTINUED) == pid &&
          WIFCONTINUED(status) && status == 0xFFFF);
    check("  once", waitpid(pid, &status, WCONTINUED | WNOHANG) == 0);
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    check("  then the kill", WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
}

/* ---- robust mutexes, FUTEX_WAKE_OP, bitsets ---- */

static pthread_mutex_t robust;
static volatile int holder_ready;

static void *die_holding(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&robust);
    holder_ready = 1;
    sleep_ms((long)(intptr_t)arg);
    return 0;     /* exits without unlocking: musl's pthread_exit releases it */
}

/* Dies past musl (the exit system call itself): only the kernel walks its robust list. */
static void *die_raw(void *arg)
{
    pthread_mutex_lock(&robust);
    holder_ready = 1;
    sleep_ms((long)(intptr_t)arg);
    syscall(SYS_exit, 0);
    return 0;
}

/* In a child: such a thread leaves musl's thread list broken. Exit code 0 = all good. */
static int kernel_robust(void)
{
    pthread_t th;
    int bad = 0;

    holder_ready = 0;
    pthread_create(&th, 0, die_raw, (void *)0);

    while (!holder_ready)
        sleep_ms(5);

    sleep_ms(30);
    bad |= pthread_mutex_lock(&robust) != EOWNERDEAD;
    bad |= (pthread_mutex_consistent(&robust) != 0 || pthread_mutex_unlock(&robust) != 0) << 1;

    /* Blocked on it (FUTEX_WAITERS) when the owner dies: woken by the kernel. */
    holder_ready = 0;
    pthread_create(&th, 0, die_raw, (void *)100);

    while (!holder_ready)
        sleep_ms(5);

    bad |= (pthread_mutex_lock(&robust) != EOWNERDEAD) << 2;

    return bad;
}

#define FUTEX_WAIT 0
#define FUTEX_WAKE_OP 5
#define FUTEX_WAIT_BITSET 9
#define FUTEX_WAKE_BITSET 10
#define FUTEX_OP(op, oparg, cmp, cmparg) \
    ((((op) & 0xf) << 28) | (((cmp) & 0xf) << 24) | (((oparg) & 0xfff) << 12) | ((cmparg) & 0xfff))

static long futex(volatile int *addr, int op, int val, long val2, volatile int *addr2, int val3)
{
    return syscall(SYS_futex, addr, op, val, val2, addr2, val3);
}

static volatile int f1, f2, f3;
static volatile int woke1, woke2, woke3;

static void *wait_f1(void *a) { (void)a; futex(&f1, FUTEX_WAIT, 0, 0, 0, 0); woke1 = 1; return 0; }
static void *wait_f2(void *a) { (void)a; futex(&f2, FUTEX_WAIT, 0, 0, 0, 0); woke2 = 1; return 0; }
static void *wait_f3(void *a) { (void)a; futex(&f3, FUTEX_WAIT_BITSET, 0, 0, 0, 1); woke3 = 1; return 0; }

static void futexes(void)
{
    pthread_mutexattr_t attr;
    pthread_t th;

    /* musl gives the kernel only process-shared robust mutexes; it releases private ones itself. */
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST);
    pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED);
    pthread_mutex_init(&robust, &attr);

    holder_ready = 0;
    pthread_create(&th, 0, die_holding, (void *)0);
    pthread_join(th, 0);
    int r = pthread_mutex_lock(&robust);
    check("robust mutex of an ended thread -> EOWNERDEAD", r == EOWNERDEAD);
    check("  consistent, unlock, lock again", pthread_mutex_consistent(&robust) == 0 &&
          pthread_mutex_unlock(&robust) == 0 && pthread_mutex_lock(&robust) == 0 &&
          pthread_mutex_unlock(&robust) == 0);

    /* A waiter blocked on the lock is woken when the owner dies. */
    holder_ready = 0;
    pthread_create(&th, 0, die_holding, (void *)100);
    while (!holder_ready)
        sleep_ms(5);
    r = pthread_mutex_lock(&robust);
    check("a waiter is woken by the owner's death", r == EOWNERDEAD);
    pthread_mutex_consistent(&robust);
    pthread_mutex_unlock(&robust);
    pthread_join(th, 0);

    pid_t pid = fork();
    int status = 0;

    if (pid == 0)
        _exit(kernel_robust());

    waitpid(pid, &status, 0);
    check("kernel: owner exits past musl -> EOWNERDEAD", WIFEXITED(status) && (WEXITSTATUS(status) & 3) == 0);
    check("kernel: and a blocked waiter is woken", WIFEXITED(status) && (WEXITSTATUS(status) & 4) == 0);

    void *head = 0;
    size_t len = 0;
    check("get_robust_list (musl registered one)", syscall(SYS_get_robust_list, 0, &head, &len) == 0 &&
          head != 0 && len == 3 * sizeof(long));
    errno = 0;
    check("get_robust_list of another process -> ESRCH",
          syscall(SYS_get_robust_list, getppid(), &head, &len) == -1 && errno == ESRCH);

    /* FUTEX_WAKE_OP: f2 += 5; wake f1; and f2 if it was 0. */
    pthread_t a, b;

    f1 = f2 = 0;
    woke1 = woke2 = 0;
    pthread_create(&a, 0, wait_f1, 0);
    pthread_create(&b, 0, wait_f2, 0);
    sleep_ms(50);
    long n = futex(&f1, FUTEX_WAKE_OP, 1, 1, &f2, FUTEX_OP(1 /* ADD */, 5, 0 /* EQ */, 0));
    pthread_join(a, 0);
    pthread_join(b, 0);
    check("FUTEX_WAKE_OP: both woken, *addr2 changed", n == 2 && woke1 && woke2 && f2 == 5);

    f1 = 0;
    woke1 = 0;
    pthread_create(&a, 0, wait_f1, 0);
    sleep_ms(50);
    n = futex(&f1, FUTEX_WAKE_OP, 1, 1, &f2, FUTEX_OP(8 | 0 /* SET, 1 << oparg */, 3, 0 /* EQ */, 0));
    pthread_join(a, 0);
    check("FUTEX_WAKE_OP: compare false, OPARG_SHIFT", n == 1 && woke1 && f2 == 8);
    errno = 0;
    check("FUTEX_WAKE_OP: bad op -> ENOSYS", futex(&f1, FUTEX_WAKE_OP, 1, 1, &f2,
          FUTEX_OP(7, 0, 0, 0)) == -1 && errno == ENOSYS);

    f3 = 0;
    woke3 = 0;
    pthread_create(&a, 0, wait_f3, 0);
    sleep_ms(50);
    long n2 = futex(&f3, FUTEX_WAKE_BITSET, 1, 0, 0, 2);
    long n1 = futex(&f3, FUTEX_WAKE_BITSET, 1, 0, 0, 1);
    pthread_join(a, 0);
    check("FUTEX_WAKE_BITSET wakes only matching waiters", n2 == 0 && n1 == 1 && woke3);
}

/* ---- /proc/self/fd, cwd, maps ---- */

static int slurp(const char *path, char *buf, int size)
{
    int fd = open(path, O_RDONLY);
    int len = 0, n;

    if (fd < 0)
        return -1;

    while (len < size - 1 && (n = (int)read(fd, buf + len, (size_t)(size - 1 - len))) > 0)
        len += n;

    close(fd);
    buf[len] = '\0';
    return len;
}

/* Is addr inside the "start-end rwxp ... [stack]" line of a maps text? */
static int stack_line_holds(const char *maps, unsigned long addr)
{
    for (const char *line = maps; *line; )
    {
        const char *end = strchr(line, '\n');
        unsigned long lo, hi;

        if (!end)
            break;

        if (end - line > 7 && !strncmp(end - 7, "[stack]", 7) && sscanf(line, "%lx-%lx", &lo, &hi) == 2)
            return lo <= addr && addr < hi;

        line = end + 1;
    }

    return 0;
}

static int link_is(const char *path, const char *want)
{
    char buf[128];
    ssize_t n = readlink(path, buf, sizeof(buf) - 1);

    if (n < 0)
        return 0;

    buf[n] = '\0';
    return strcmp(buf, want) == 0;
}

static void proc_files(void)
{
    char path[64], buf[4096], want[64];
    struct stat a, b;

    mkdir("/tmp", 0755);
    int fd = open("/tmp/l7file", O_RDWR | O_CREAT | O_TRUNC, 0644);
    write(fd, "proc fd\n", 8);
    snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);

    check("readlink /proc/self/fd/N: the path", link_is(path, "/tmp/l7file"));
    check("stat /proc/self/fd/N: the file itself", stat(path, &a) == 0 && fstat(fd, &b) == 0 &&
          a.st_ino == b.st_ino && a.st_size == 8);
    check("open /proc/self/fd/N reads the file", slurp(path, buf, sizeof(buf)) == 8 &&
          strcmp(buf, "proc fd\n") == 0);

    int p[2];

    pipe(p);
    snprintf(path, sizeof(path), "/proc/self/fd/%d", p[0]);
    ssize_t n = readlink(path, buf, sizeof(buf) - 1);
    check("a pipe: pipe:[n]", n > 6 && memcmp(buf, "pipe:[", 6) == 0);

    snprintf(want, sizeof(want), "/proc/%d/fd/%d", getpid(), fd);
    check("/proc/<pid>/fd/N too", link_is(want, "/tmp/l7file"));
    errno = 0;
    check("a closed fd -> ENOENT", readlink("/proc/self/fd/15", buf, sizeof(buf)) == -1 && errno == ENOENT);

    DIR *dir = opendir("/proc/self/fd");
    int seen = 0, count = 0;
    struct dirent *e;

    while (dir && (e = readdir(dir)) != 0)
    {
        if (e->d_name[0] == '.')
            continue;

        count++;
        seen |= atoi(e->d_name) == fd ? 1 : 0;
        seen |= atoi(e->d_name) == p[1] ? 2 : 0;
    }

    if (dir)
        closedir(dir);

    /* 0, 1, 2, the file, the pipe's two ends, and the directory being read. */
    check("readdir /proc/self/fd lists them", seen == 3 && count == 7);
    close(p[0]);
    close(p[1]);
    close(fd);

    chdir("/tmp");
    check("readlink /proc/self/cwd", link_is("/proc/self/cwd", "/tmp"));
    check("stat /proc/self/cwd: a directory", stat("/proc/self/cwd", &a) == 0 && S_ISDIR(a.st_mode));
    chdir("/");

    /* maps: our image, the stack (its top: 3GB on i386, near 4GB on x86-64), an mmap, PROT_NONE. */
    char *m = mmap((void *)0x50000000, 3 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);

    mprotect(m + 4096, 4096, PROT_NONE);
    int len = slurp("/proc/self/maps", buf, sizeof(buf));

    check("/proc/self/maps: the program", len > 0 && strstr(buf, "r-xp 00000000 00:00 0") &&
          strstr(buf, " " SELF "\n"));
    check("  [stack] holds this frame", stack_line_holds(buf, (unsigned long)&len));
    check("  the mmap, split by PROT_NONE", strstr(buf, "50000000-50001000 rwxp") &&
          strstr(buf, "50001000-50002000 ---p") && strstr(buf, "50002000-50003000 rwxp"));
    munmap(m, 3 * 4096);
}

int main(int argc, char **argv)
{
    /* exec drops the sigaltstack (asked by a child that had one). */
    if (argc == 2 && strcmp(argv[1], "--altstack-check") == 0)
    {
        stack_t old;

        return sigaltstack(0, &old) == 0 && old.ss_flags == SS_DISABLE ? 0 : 1;
    }

    altstacks();

    pid_t pid = fork();

    if (pid == 0)
    {
        stack_t ss = { .ss_sp = altstack, .ss_size = sizeof(altstack) }, old;

        sigaltstack(&ss, 0);

        /* Kept by fork... */
        if (fork() == 0)
            _exit(sigaltstack(0, &old) == 0 && old.ss_sp == altstack ? 0 : 1);

        int st = 0;

        wait(&st);

        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
            _exit(2);

        /* ...and dropped by exec. */
        execl(SELF, SELF, "--altstack-check", (char *)0);
        _exit(3);
    }

    int status = 0;

    waitpid(pid, &status, 0);
    check("sigaltstack: kept by fork, dropped by exec", WIFEXITED(status) && WEXITSTATUS(status) == 0);

    realtime();
    timedwait();
    cancellation();
#ifndef __x86_64__
    thread_area();
#endif
    continued();
    futexes();
    proc_files();
    printf("%d failure(s)\n", failures);
    return failures != 0;
}
