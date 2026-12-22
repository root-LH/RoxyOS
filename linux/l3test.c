/*
 * ROADMAP 10 L3: signal handlers with Linux signal frames, one check
 * per line. Built against musl: sigaction goes through rt_sigaction with
 * musl's restorers (sigreturn / rt_sigreturn).
 *
 *   delivery   handler, SA_SIGINFO (siginfo, ucontext), mask in handler,
 *              sa_mask, SA_NODEFER, SA_RESETHAND, blocked then unblocked,
 *              no SA_RESTORER (i386: the kernel's own trampoline; x86-64: SIGSEGV)
 *   context    integer and FPU registers survive asynchronous handlers
 *   syscalls   EINTR, SA_RESTART, nanosleep rem, pause, sigsuspend
 *   timers     setitimer / getitimer, alarm
 *   children   SIGCHLD with siginfo, SIGCHLD ignored = no zombies,
 *              a caught signal sent to a stopped child
 *   faults     SIGSEGV and SIGFPE handlers leaving with siglongjmp
 *   exec       handlers reset, SIG_IGN and the mask kept
 */
#define _GNU_SOURCE     /* REG_EIP, REG_RIP */
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <ucontext.h>

#ifdef __x86_64__
#define REG_IP REG_RIP
#else
#define REG_IP REG_EIP
#endif

static int failures;

static void check(const char *what, int ok)
{
    printf("%-46s %s\n", what, ok ? "ok" : "FAIL");
    failures += !ok;
}

static volatile sig_atomic_t hits, last_sig, order[4], order_n;

static void count_handler(int sig)
{
    hits++;
    last_sig = sig;

    if (order_n < 4)
        order[order_n++] = sig;
}

static void set_handler(int sig, void (*fn)(int), int flags)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = fn;
    sa.sa_flags = flags;
    sigaction(sig, &sa, NULL);
}

static int blocked_now(int sig)
{
    sigset_t cur;

    sigprocmask(SIG_SETMASK, NULL, &cur);
    return sigismember(&cur, sig);
}

static void reset(void)
{
    hits = last_sig = order_n = 0;
}

/* ---- delivery ---- */

static volatile int usr1_blocked_inside;

static void mask_probe(int sig)
{
    (void)sig;
    usr1_blocked_inside = blocked_now(SIGUSR1);
    raise(SIGUSR2);             /* blocked by sa_mask: comes after we return */
    order[order_n++] = SIGUSR1;
}

static volatile siginfo_t got_info;
static volatile int got_uc;

static void info_handler(int sig, siginfo_t *info, void *uc)
{
    (void)sig;
    memcpy((void *)&got_info, info, sizeof(*info));
    got_uc = uc != NULL && ((ucontext_t *)uc)->uc_mcontext.gregs[REG_IP] != 0;
}

static volatile int depth, max_depth;

static void nodefer_handler(int sig)
{
    depth++;

    if (depth > max_depth)
        max_depth = depth;

    if (depth < 3)
        raise(sig);

    depth--;
}

static void test_delivery(void)
{
    reset();
    check("signal() returns SIG_DFL first", signal(SIGUSR1, count_handler) == SIG_DFL);
    raise(SIGUSR1);
    check("raise(SIGUSR1) runs the handler", hits == 1 && last_sig == SIGUSR1);
    signal(SIGTERM, count_handler);
    kill(getpid(), SIGTERM);
    check("a caught SIGTERM does not end the process", hits == 2 && last_sig == SIGTERM);
    signal(SIGTERM, SIG_DFL);

    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = info_handler;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGUSR2, &sa, NULL);
    kill(getpid(), SIGUSR2);
    check("SA_SIGINFO: si_signo, SI_USER, si_pid",
          got_info.si_signo == SIGUSR2 && got_info.si_code == SI_USER && got_info.si_pid == getpid());
    check("SA_SIGINFO: ucontext with eip / rip", got_uc);
    raise(SIGUSR2);
    check("raise: si_code SI_TKILL", got_info.si_code == SI_TKILL);

    reset();
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = mask_probe;
    sigaddset(&sa.sa_mask, SIGUSR2);
    sigaction(SIGUSR1, &sa, NULL);
    set_handler(SIGUSR2, count_handler, 0);
    raise(SIGUSR1);
    check("own signal blocked inside its handler", usr1_blocked_inside);
    check("sa_mask holds SIGUSR2 until the handler returns",
          order_n == 2 && order[0] == SIGUSR1 && order[1] == SIGUSR2);
    check("mask restored after the handler", !blocked_now(SIGUSR1) && !blocked_now(SIGUSR2));

    set_handler(SIGUSR1, nodefer_handler, SA_NODEFER);
    raise(SIGUSR1);
    check("SA_NODEFER: nested to depth 3", max_depth == 3);

    reset();
    set_handler(SIGUSR1, count_handler, SA_RESETHAND);
    raise(SIGUSR1);

    struct sigaction now;

    sigaction(SIGUSR1, NULL, &now);
    check("SA_RESETHAND: back to SIG_DFL", hits == 1 && now.sa_handler == SIG_DFL);

    reset();
    signal(SIGUSR1, count_handler);

    sigset_t set;

    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigprocmask(SIG_BLOCK, &set, NULL);
    raise(SIGUSR1);
    raise(SIGUSR1);
    check("blocked: not delivered", hits == 0);

    sigset_t pend;

    check("sigpending shows it", sigpending(&pend) == 0 && sigismember(&pend, SIGUSR1));
    sigprocmask(SIG_UNBLOCK, &set, NULL);
    check("unblocked: delivered once, at once", hits == 1);

    reset();
    sigprocmask(SIG_BLOCK, &set, NULL);
    raise(SIGUSR1);
    signal(SIGUSR1, SIG_IGN);
    check("SIG_IGN drops the pending one", sigpending(&pend) == 0 && !sigismember(&pend, SIGUSR1));
    sigprocmask(SIG_UNBLOCK, &set, NULL);
    signal(SIGUSR1, SIG_DFL);

#ifdef __x86_64__
    /* x86-64 has no trampoline: a handler without SA_RESTORER is a SIGSEGV, as on Linux. */
    struct { void (*handler)(int); unsigned long flags; void (*restorer)(void); unsigned mask[2]; } k;
    int status = 0;
    pid_t pid = fork();

    if (pid == 0)
    {
        memset(&k, 0, sizeof(k));
        k.handler = count_handler;
        syscall(SYS_rt_sigaction, SIGUSR1, &k, NULL, 8);
        raise(SIGUSR1);
        _exit(0);
    }

    waitpid(pid, &status, 0);
    check("a handler without SA_RESTORER -> SIGSEGV", WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
#else
    /* No SA_RESTORER: the handler returns through the kernel's trampoline on the stack. */
    struct { void (*handler)(int); unsigned long flags; void (*restorer)(void); unsigned mask[2]; } k;

    reset();
    memset(&k, 0, sizeof(k));
    k.handler = count_handler;
    check("rt_sigaction without SA_RESTORER",
          syscall(SYS_rt_sigaction, SIGUSR1, &k, NULL, 8) == 0);
    raise(SIGUSR1);
    check("... handler returns via the frame trampoline", hits == 1);

    k.flags = SA_SIGINFO;
    k.handler = (void (*)(int))(void *)info_handler;
    syscall(SYS_rt_sigaction, SIGUSR1, &k, NULL, 8);
    got_info.si_signo = 0;
    raise(SIGUSR1);
    check("... and the rt trampoline (SA_SIGINFO)", got_info.si_signo == SIGUSR1);
#endif
    signal(SIGUSR1, SIG_DFL);
}

/* ---- context: registers and FPU across asynchronous handlers ---- */

static volatile int ticks;

static void fpu_mess(int sig)
{
    (void)sig;

    volatile double x = 3.0;

    for (int i = 0; i < 20; i++)
        x = x * 1.7 + 0.3;

    ticks++;
}

/* Floating point and integer work kept in registers for a long time. */
static __attribute__((noinline)) void crunch(double *fsum, unsigned int *isum)
{
    double s = 0;
    unsigned int is = 0;

    for (int round = 0; round < 150; round++)
        for (int i = 1; i <= 20000; i++)
        {
            s += 1.0 / i;
            is = is * 31 + (unsigned int)i;
        }

    *fsum = s;
    *isum = is;
}

static void test_context(void)
{
    struct itimerval it = { { 0, 2000 }, { 0, 2000 } };    /* every 2 ms */
    double sum, ref;
    unsigned int isum, iref;

    set_handler(SIGALRM, fpu_mess, SA_RESTART);
    setitimer(ITIMER_REAL, &it, NULL);
    crunch(&sum, &isum);
    memset(&it, 0, sizeof(it));
    setitimer(ITIMER_REAL, &it, NULL);
    signal(SIGALRM, SIG_DFL);

    int during = ticks;

    crunch(&ref, &iref);

    check("timer handlers ran during the loop", during >= 5);
    check("FPU sum unchanged by handlers", ref == sum && sum != 0);
    check("integer registers unchanged by handlers", iref == isum);
}

/* ---- system calls cut short ---- */

static int pipe_w = -1;

static void write_byte(int sig)
{
    (void)sig;
    write(pipe_w, "r", 1);
    hits++;
}

static void one_shot(int ms)
{
    struct itimerval it = { { 0, 0 }, { ms / 1000, ms % 1000 * 1000 } };

    setitimer(ITIMER_REAL, &it, NULL);
}

static void test_syscalls(void)
{
    int fds[2];
    char c;

    pipe(fds);
    pipe_w = fds[1];

    reset();
    set_handler(SIGALRM, count_handler, 0);
    one_shot(50);
    errno = 0;
    check("read without SA_RESTART -> EINTR", read(fds[0], &c, 1) == -1 && errno == EINTR && hits == 1);

    reset();
    set_handler(SIGALRM, write_byte, SA_RESTART);
    one_shot(50);
    check("read with SA_RESTART restarts and reads", read(fds[0], &c, 1) == 1 && c == 'r' && hits == 1);

    reset();
    set_handler(SIGALRM, count_handler, SA_RESTART);
    one_shot(50);

    struct timespec req = { 2, 0 }, rem = { 0, 0 };

    errno = 0;
    check("nanosleep -> EINTR even with SA_RESTART", nanosleep(&req, &rem) == -1 && errno == EINTR);
    check("... rem about 1.95 s", rem.tv_sec == 1 && rem.tv_nsec > 800000000);

    reset();
    one_shot(30);
    errno = 0;
    check("pause -> EINTR after the handler", pause() == -1 && errno == EINTR && hits == 1);

    /* waitpid restarts with SA_RESTART. */
    reset();
    pid_t pid = fork();

    if (pid == 0)
    {
        usleep(150000);
        _exit(4);
    }

    one_shot(30);

    int status = 0;

    check("waitpid restarts after a SA_RESTART handler",
          waitpid(pid, &status, 0) == pid && WEXITSTATUS(status) == 4 && hits == 1);

    /* sigsuspend: wait with SIGUSR1 unblocked, blocked again afterwards. */
    sigset_t block, empty;

    reset();
    signal(SIGUSR1, count_handler);
    sigemptyset(&block);
    sigaddset(&block, SIGUSR1);
    sigemptyset(&empty);
    sigprocmask(SIG_BLOCK, &block, NULL);

    pid_t parent = getpid();

    pid = fork();

    if (pid == 0)
    {
        usleep(50000);
        kill(parent, SIGUSR1);
        _exit(0);
    }

    errno = 0;
    check("sigsuspend -> EINTR after the handler",
          sigsuspend(&empty) == -1 && errno == EINTR && hits == 1);
    check("... SIGUSR1 blocked again", blocked_now(SIGUSR1));
    sigprocmask(SIG_UNBLOCK, &block, NULL);
    waitpid(pid, NULL, 0);
    signal(SIGUSR1, SIG_DFL);
    signal(SIGALRM, SIG_DFL);

    close(fds[0]);
    close(fds[1]);
}

/* ---- timers ---- */

static void test_timers(void)
{
    struct itimerval it = { { 0, 0 }, { 3, 0 } }, cur;

    setitimer(ITIMER_REAL, &it, NULL);
    check("getitimer: about 3 s left", getitimer(ITIMER_REAL, &cur) == 0 &&
          (cur.it_value.tv_sec == 2 || cur.it_value.tv_sec == 3) && cur.it_interval.tv_sec == 0);
    check("alarm(5) returns the 3 s left", alarm(5) == 3);
    check("alarm(0) returns 5 and cancels", alarm(0) == 5);
    check("getitimer: off", getitimer(ITIMER_REAL, &cur) == 0 &&
          cur.it_value.tv_sec == 0 && cur.it_value.tv_usec == 0);

    errno = 0;
    check("setitimer(ITIMER_PROF) -> EINVAL", setitimer(ITIMER_PROF, &it, NULL) == -1 && errno == EINVAL);

    reset();
    signal(SIGALRM, count_handler);
    alarm(1);
    pause();
    check("alarm(1) + pause: SIGALRM", hits == 1 && last_sig == SIGALRM);
    signal(SIGALRM, SIG_DFL);
}

/* ---- children ---- */

static volatile siginfo_t chld;
static volatile int chld_hits;

static void on_child(int sig, siginfo_t *info, void *uc)
{
    (void)sig;
    (void)uc;
    memcpy((void *)&chld, info, sizeof(*info));
    chld_hits++;
}

static void test_children(void)
{
    struct sigaction sa;
    sigset_t block, old;

    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_child;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(SIGCHLD, &sa, NULL);

    sigemptyset(&block);
    sigaddset(&block, SIGCHLD);
    sigprocmask(SIG_BLOCK, &block, &old);

    pid_t pid = fork();

    if (pid == 0)
        _exit(5);

    while (!chld_hits)
        sigsuspend(&old);

    sigprocmask(SIG_SETMASK, &old, NULL);
    check("SIGCHLD: CLD_EXITED, pid, status 5", chld.si_code == CLD_EXITED &&
          chld.si_pid == pid && chld.si_status == 5);
    waitpid(pid, NULL, 0);

    chld_hits = 0;
    pid = fork();

    if (pid == 0)
    {
        for (;;)
            pause();
    }

    kill(pid, SIGKILL);

    while (!chld_hits)
        usleep(10000);

    check("SIGCHLD: CLD_KILLED, SIGKILL", chld.si_code == CLD_KILLED && chld.si_status == SIGKILL);
    waitpid(pid, NULL, 0);

    /* A caught signal sent to a stopped child runs when it continues. */
    int fds[2];

    pipe(fds);
    pid = fork();

    if (pid == 0)
    {
        close(fds[0]);
        pipe_w = fds[1];
        signal(SIGUSR1, write_byte);

        for (;;)
            pause();
    }

    close(fds[1]);
    fcntl(fds[0], F_SETFL, O_NONBLOCK);
    usleep(30000);
    chld_hits = 0;
    kill(pid, SIGSTOP);

    int status;

    waitpid(pid, &status, WUNTRACED);
    check("SIGCHLD: CLD_STOPPED", chld_hits >= 1 && chld.si_code == CLD_STOPPED);
    kill(pid, SIGUSR1);
    usleep(50000);

    char c;

    errno = 0;
    check("stopped child: handler waits", read(fds[0], &c, 1) == -1 && errno == EAGAIN);
    kill(pid, SIGCONT);
    usleep(50000);
    check("... runs after SIGCONT", read(fds[0], &c, 1) == 1 && c == 'r');
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    close(fds[0]);

    /* SIGCHLD ignored: children do not become zombies. */
    signal(SIGCHLD, SIG_IGN);
    pid = fork();

    if (pid == 0)
        _exit(0);

    usleep(50000);
    errno = 0;
    check("SIGCHLD ignored: nothing to wait for", waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD);
    signal(SIGCHLD, SIG_DFL);
}

/* ---- faults ---- */

/* Not mapped; volatile so the compiler cannot see the address. */
static volatile unsigned long bad_address = 16;

static sigjmp_buf jump;
static volatile siginfo_t fault;

static void on_fault(int sig, siginfo_t *info, void *uc)
{
    (void)uc;
    memcpy((void *)&fault, info, sizeof(*info));
    siglongjmp(jump, sig);
}

static void test_faults(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);

    int sig = sigsetjmp(jump, 1);

    if (sig == 0)
    {
        *(volatile int *)bad_address = 1;
        check("write to address 16 faults", 0);
    }

    check("SIGSEGV handler, si_addr 16, SEGV_MAPERR", sig == SIGSEGV &&
          fault.si_addr == (void *)16 && fault.si_code == SEGV_MAPERR);
    check("siglongjmp restored the mask", !blocked_now(SIGSEGV));

    volatile int zero = 0;

    sig = sigsetjmp(jump, 1);

    if (sig == 0)
    {
        volatile int q = 10 / zero;
        (void)q;
        check("division by zero faults", 0);
    }

    check("SIGFPE handler, FPE_INTDIV", sig == SIGFPE && fault.si_code == FPE_INTDIV);

    signal(SIGSEGV, SIG_DFL);
    signal(SIGFPE, SIG_DFL);

    pid_t pid = fork();

    if (pid == 0)
    {
        *(volatile int *)bad_address = 1;
        _exit(0);
    }

    int status;

    check("uncaught SIGSEGV still ends a child", waitpid(pid, &status, 0) == pid &&
          WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
}

/* ---- exec ---- */

static int exec_check(void)
{
    struct sigaction a, b;

    sigaction(SIGUSR1, NULL, &a);
    sigaction(SIGUSR2, NULL, &b);

    return a.sa_handler == SIG_DFL && b.sa_handler == SIG_IGN && blocked_now(SIGHUP) ? 0 : 1;
}

static void test_exec(const char *self)
{
    pid_t pid = fork();

    if (pid == 0)
    {
        sigset_t set;

        signal(SIGUSR1, count_handler);
        signal(SIGUSR2, SIG_IGN);
        sigemptyset(&set);
        sigaddset(&set, SIGHUP);
        sigprocmask(SIG_BLOCK, &set, NULL);
        execl(self, self, "exec-check", (char *)NULL);
        _exit(99);
    }

    int status;

    check("exec: handler reset, SIG_IGN and mask kept",
          waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "exec-check") == 0)
        return exec_check();

    setvbuf(stdout, NULL, _IONBF, 0);

    test_delivery();
    test_context();
    test_syscalls();
    test_timers();
    test_children();
    test_faults();
    test_exec(argv[0]);

    printf("%d failure(s)\n", failures);

    return failures ? 1 : 0;
}
