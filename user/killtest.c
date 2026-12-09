#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <signal.h>
#include <fcntl.h>
#include <errno.h>

/*
 * kill(): a child spinning in user mode, a child asleep in sys_sleep and a
 * child blocked reading stdin are all ended by SIGKILL (exit code EXIT_KILLED). WNOHANG and
 * kill() of kernel threads / missing pids are checked too.
 *
 * Signals: SIGTERM's exit code, stop / continue with WUNTRACED (a stopped
 * child does not run, a sleep or a blocked read resumes after SIGCONT),
 * signals to a process group, signal 0, ignored and invalid signals.
 */

static int failures;

static void check(const char *what, int ok)
{
    printf("%-34s %s\n", what, ok ? "ok" : "FAIL");

    if (!ok)
        failures++;
}

static int spawn(int mode)
{
    fflush(stdout);

    int pid = fork();

    if (pid != 0)
        return pid;

    if (mode == 0)
    {
        for (volatile unsigned i = 0;; i++)
            ;
    }
    else if (mode == 1)
    {
        sleep(100);
    }
    else
    {
        char c;
        read(0, &c, 1);
    }

    exit(0);
}

/* A child running fn(arg); returns its pid. */
static int child(void (*fn)(int), int arg)
{
    fflush(stdout);

    int pid = fork();

    if (pid == 0)
    {
        fn(arg);
        exit(0);
    }

    return pid;
}

static void spin(int arg)
{
    (void)arg;

    for (volatile unsigned i = 0;; i++)
        ;
}

/* Writes a byte to fd every 20 ms. */
static void ticker(int fd)
{
    for (;;)
    {
        write(fd, "t", 1);
        msleep(20);
    }
}

/* Exits with the first byte read from fd. */
static void read_one(int fd)
{
    char c = 0;

    exit(read(fd, &c, 1) == 1 ? c : 100 + errno);
}

static void nap(int arg)
{
    (void)arg;
    msleep(300);
    exit(7);
}

/* Bytes waiting in a nonblocking pipe (read and dropped). */
static int drain(int fd)
{
    char buf[64];
    int total = 0, n;

    while ((n = read(fd, buf, sizeof(buf))) > 0)
        total += n;

    return total;
}

static void signal_tests(void)
{
    int status = 0;

    int pid = child(spin, 0);
    msleep(30);
    check("kill(pid, 0) on a live child", kill(pid, 0) == 0);
    check("kill(pid, 99) -> EINVAL", kill(pid, 99) == -1 && errno == EINVAL);
    check("SIGCHLD is ignored", kill(pid, SIGCHLD) == 0 &&
          (msleep(30), waitpid(pid, &status, WNOHANG)) == 0);
    kill(pid, SIGTERM);
    check("SIGTERM status = 143", waitpid(pid, &status, 0) == pid && WEXITCODE(status) == 128 + SIGTERM);
    check("WIFSIGNALED / WTERMSIG", WIFSIGNALED(status) && !WIFEXITED(status) &&
          WTERMSIG(status) == SIGTERM && status == SIGTERM);

    /* Stop a spinning child: reported once, with the signal. */
    pid = child(spin, 0);
    msleep(30);
    kill(pid, SIGSTOP);
    check("WUNTRACED reports SIGSTOP", waitpid(pid, &status, WUNTRACED) == pid &&
          WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP);
    check("a stop is reported once", waitpid(pid, &status, WNOHANG | WUNTRACED) == 0);
    check("without WUNTRACED: still running", waitpid(pid, &status, WNOHANG) == 0);
    kill(pid, SIGCONT);
    kill(pid, SIGINT);
    check("continued, then SIGINT = 130", waitpid(pid, &status, 0) == pid && WEXITCODE(status) == 130);

    /* A stopped child does not run: its ticks stop until SIGCONT. */
    int fds[2];
    pipe(fds);
    fcntl(fds[0], F_SETFL, O_NONBLOCK);
    pid = child(ticker, fds[1]);
    msleep(100);
    check("ticker runs", drain(fds[0]) > 0);
    kill(pid, SIGTSTP);
    check("ticker stopped (SIGTSTP)", waitpid(pid, &status, WUNTRACED) == pid &&
          WSTOPSIG(status) == SIGTSTP);
    drain(fds[0]);
    msleep(150);
    check("no ticks while stopped", drain(fds[0]) == 0);
    kill(pid, SIGCONT);
    msleep(100);
    check("ticks again after SIGCONT", drain(fds[0]) > 0);
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    close(fds[0]);
    close(fds[1]);

    /* A read blocked when the stop came runs again after SIGCONT (no EINTR). */
    pipe(fds);
    pid = child(read_one, fds[0]);
    msleep(50);
    kill(pid, SIGTSTP);
    check("blocked reader stops", waitpid(pid, &status, WUNTRACED) == pid && WIFSTOPPED(status));
    write(fds[1], "x", 1);
    msleep(50);
    check("stopped reader leaves the byte", waitpid(pid, &status, WNOHANG) == 0);
    kill(pid, SIGCONT);
    check("reader resumes and reads it", waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 'x');
    close(fds[0]);
    close(fds[1]);

    /* A stopped sleep finishes after SIGCONT. */
    pid = child(nap, 0);
    msleep(50);
    kill(pid, SIGSTOP);
    waitpid(pid, &status, WUNTRACED);
    msleep(400);
    check("stopped sleeper has not exited", waitpid(pid, &status, WNOHANG) == 0);
    kill(pid, SIGCONT);
    check("sleeper exits 7 after SIGCONT", waitpid(pid, &status, 0) == pid &&
          WIFEXITED(status) && WEXITSTATUS(status) == 7 && status == 7 << 8);

    /* A process group gets the signal as a whole. */
    int a = child(spin, 0);
    int b = child(spin, 0);
    setpgid(a, a);
    setpgid(b, a);
    msleep(30);
    check("kill(-pgid, SIGTERM)", kill(-a, SIGTERM) == 0);
    check("both group members end", waitpid(a, &status, 0) == a && WEXITCODE(status) == 143 &&
          waitpid(b, &status, 0) == b && WEXITCODE(status) == 143);
    check("kill(-missing group) -> ESRCH", kill(-a, SIGTERM) == -1 && errno == ESRCH);

    check("strsignal(SIGTSTP)", strcmp(strsignal(SIGTSTP), "Stopped") == 0);
    check("signal_number(\"sigint\") = 2", signal_number("sigint") == SIGINT);
    check("signal_number(\"TSTP\") = 20", signal_number("TSTP") == SIGTSTP);
    check("signal_name(9) = KILL", strcmp(signal_name(9), "KILL") == 0);
}

int main(void)
{
    int status = 0;

    int spinner = spawn(0);
    msleep(50);
    check("WNOHANG on a running child = 0", waitpid(spinner, &status, WNOHANG) == 0);
    check("kill(spinner, SIGKILL)", kill(spinner, SIGKILL) == 0);
    check("spinner status = EXIT_KILLED",
          waitpid(spinner, &status, 0) == spinner && WEXITCODE(status) == EXIT_KILLED);

    int sleeper = spawn(1);
    msleep(50);
    kill(sleeper, SIGKILL);
    check("sleeper status = EXIT_KILLED",
          waitpid(sleeper, &status, 0) == sleeper && WEXITCODE(status) == EXIT_KILLED);

    int reader = spawn(2);
    msleep(50);
    kill(reader, SIGKILL);
    check("stdin reader status = EXIT_KILLED",
          waitpid(reader, &status, 0) == reader && WEXITCODE(status) == EXIT_KILLED);

    check("kill(kernel thread) fails", kill(1, SIGKILL) == -1);
    check("kill(missing pid) fails", kill(12345, SIGKILL) == -1);
    check("kill(killed child) fails", kill(spinner, SIGKILL) == -1);

    signal_tests();

    printf("%d failure(s)\n", failures);

    return failures;
}
