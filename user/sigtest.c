#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <setjmp.h>
#include <errno.h>
#include <sys/wait.h>

/*
 * Signal handlers through RoxyOS libc (ROADMAP 9A-2): signal / sigaction
 * (with SA_SIGINFO), sigprocmask and pending signals, alarm + pause,
 * EINTR and SA_RESTART, sleep cut short, SIGCHLD, a SIGSEGV handler
 * leaving with longjmp, and a handler's FPU use not leaking out.
 */

static int failures;

static void check(const char *what, int ok)
{
    printf("%-42s %s\n", what, ok ? "ok" : "FAIL");
    failures += !ok;
}

static volatile int hits, last;

static void counter(int sig)
{
    hits++;
    last = sig;
}

static volatile int info_pid, info_code, info_status;

static void with_info(int sig, siginfo_t *info, void *uc)
{
    (void)sig;
    (void)uc;
    info_pid = info->si_pid;
    info_code = info->si_code;
    info_status = info->si_status;
    hits++;
}

static unsigned short fpu_control_word(void)
{
    unsigned short cw;

    __asm__ volatile("fnstcw %0" : "=m"(cw));
    return cw;
}

static void set_fpu_control_word(unsigned short cw)
{
    __asm__ volatile("fldcw %0" : : "m"(cw));
}

static volatile unsigned short handler_cw;

static void float_handler(int sig)
{
    volatile double x = sig;

    handler_cw = fpu_control_word();
    set_fpu_control_word(0x037F);

    for (int i = 0; i < 10; i++)
        x = x * 3.5 - 1.25;

    hits++;
}

static jmp_buf jump;
static volatile unsigned long bad_address = 16;

static void on_segv(int sig)
{
    longjmp(jump, sig);
}

int main(void)
{
    struct sigaction sa;
    sigset_t set, pending;

    check("signal() installs a handler", signal(SIGUSR1, counter) == SIG_DFL);
    raise(SIGUSR1);
    check("raise runs it", hits == 1 && last == SIGUSR1);

    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = with_info;
    sa.sa_flags = SA_SIGINFO;
    check("sigaction(SA_SIGINFO)", sigaction(SIGUSR2, &sa, NULL) == 0);
    hits = 0;
    kill(getpid(), SIGUSR2);
    check("siginfo: SI_USER from ourselves", hits == 1 && info_code == SI_USER && info_pid == getpid());
    errno = 0;
    check("sigaction(SIGKILL) -> EINVAL", sigaction(SIGKILL, &sa, NULL) == -1 && errno == EINVAL);

    hits = 0;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigprocmask(SIG_BLOCK, &set, NULL);
    raise(SIGUSR1);
    check("blocked: waits", hits == 0 && sigpending(&pending) == 0 && sigismember(&pending, SIGUSR1));
    sigprocmask(SIG_UNBLOCK, &set, NULL);
    check("unblocked: delivered", hits == 1);

    /* alarm + pause */
    hits = 0;
    signal(SIGALRM, counter);
    check("alarm(1) = 0 (none before)", alarm(1) == 0);
    errno = 0;
    check("pause -> EINTR after SIGALRM", pause() == -1 && errno == EINTR && last == SIGALRM);

    /* A read cut short (no SA_RESTART), then restarted (SA_RESTART). */
    int fds[2];
    char c;

    pipe(fds);
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = counter;
    sigaction(SIGALRM, &sa, NULL);
    alarm(1);
    errno = 0;
    check("read -> EINTR without SA_RESTART", read(fds[0], &c, 1) == -1 && errno == EINTR);

    int pid = fork();

    if (pid == 0)
    {
        msleep(1500);
        write(fds[1], "x", 1);
        _exit(0);
    }

    signal(SIGALRM, counter);      /* signal() sets SA_RESTART */
    hits = 0;
    alarm(1);
    check("read restarts with SA_RESTART", read(fds[0], &c, 1) == 1 && c == 'x' && hits == 1);
    waitpid(pid, NULL, 0);
    close(fds[0]);
    close(fds[1]);

    alarm(1);
    check("sleep(3) cut short: 2 s left", sleep(3) == 2);

    /* The alarm need not be a whole number of seconds into the sleep: 2.05 s left is 2. */
    alarm(1);
    msleep(50);
    check("sleep(3) cut short: 2.05 s left -> 2", sleep(3) == 2);

    /* SIGCHLD with the child's exit code. */
    hits = 0;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = with_info;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(SIGCHLD, &sa, NULL);
    pid = fork();

    if (pid == 0)
        _exit(7);

    int status;

    waitpid(pid, &status, 0);
    check("SIGCHLD: CLD_EXITED, status 7", hits == 1 && info_code == CLD_EXITED &&
          info_pid == pid && info_status == 7);
    signal(SIGCHLD, SIG_DFL);

    /* A handler using the FPU does not disturb the interrupted code. */
    hits = 0;
    signal(SIGUSR1, float_handler);

    /* Round toward zero, 24-bit precision: something a handler must not see or change. */
    set_fpu_control_word(0x0C7F);
    raise(SIGUSR1);
    check("handler starts with a clean FPU", hits == 1 && handler_cw == 0x037F);
    check("FPU control word kept across a handler", fpu_control_word() == 0x0C7F);
    set_fpu_control_word(0x037F);

    /* A fault caught, left with longjmp; the mask is put back by hand. */
    signal(SIGSEGV, on_segv);

    if (setjmp(jump) == 0)
    {
        *(volatile int *)bad_address = 1;
        check("bad write faults", 0);
    }
    else
    {
        sigemptyset(&set);
        sigaddset(&set, SIGSEGV);
        sigprocmask(SIG_UNBLOCK, &set, NULL);
        check("SIGSEGV handler, longjmp out", 1);
    }

    signal(SIGSEGV, SIG_DFL);

    printf("%s: %d failure(s)\n", failures ? "FAILED" : "PASSED", failures);

    return failures ? 1 : 0;
}
