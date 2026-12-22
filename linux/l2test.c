/*
 * ROADMAP 10 L2: the system calls a static busybox-style program uses
 * beyond L1, one check per line. Built against musl: every call goes to
 * the Linux i386 system call ABI.
 *
 *   files      stat via statx / stat64 / fstat64 / fstatat64, _llseek,
 *              O_EXCL, O_DIRECTORY, O_CLOEXEC, fcntl64(F_DUPFD_CLOEXEC),
 *              access, readlink, realpath, opendir (getdents64), umask
 *   processes  wait4 status (exit code, signal, stop), vfork, getppid,
 *              uid/gid calls, uname, raise (tkill)
 *   time       clock_gettime(64), clock_getres, gettimeofday, nanosleep
 *   signals    rt_sigaction (kept; SIG_IGN works), rt_sigprocmask (kept)
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include "arch.h"

#define TEST_FILE "/tmp/l2test.txt"

static int failures;

static void check(const char *what, int ok)
{
    printf("%-44s %s\n", what, ok ? "ok" : "FAIL");
    failures += !ok;
}

/* Milliseconds of CLOCK_MONOTONIC. */
static long long mono_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void test_stat(void)
{
    struct stat st, st2;

    check("stat(\"/\") is a directory", stat("/", &st) == 0 && S_ISDIR(st.st_mode));
    check("stat(\"/bin/sh\") is a file, size > 0",
          stat("/bin/sh", &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0);
    check("lstat = stat (no symbolic links)",
          lstat("/bin/sh", &st2) == 0 && st2.st_ino == st.st_ino && st2.st_size == st.st_size);
    check("stat(\"/dev/null\") is a char device", stat("/dev/null", &st) == 0 && S_ISCHR(st.st_mode));
    errno = 0;
    check("stat(missing) -> ENOENT", stat("/no/such", &st) == -1 && errno == ENOENT);

    int fd = open(TEST_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);

    check("open(O_CREAT | O_TRUNC)", fd >= 0);
    check("write 1000 bytes", write(fd, memset(malloc(1000), 'a', 1000), 1000) == 1000);
    check("fstat size = 1000", fstat(fd, &st) == 0 && st.st_size == 1000 && S_ISREG(st.st_mode));
    check("stat ino = fstat ino", stat(TEST_FILE, &st2) == 0 && st2.st_ino == st.st_ino);
    check("mtime is about now", st.st_mtime > 1700000000 && llabs((long long)st.st_mtime - time(NULL)) < 5);
    check("fstatat(AT_FDCWD, ...)", fstatat(AT_FDCWD, TEST_FILE, &st2, 0) == 0 && st2.st_size == 1000);
    check("fstatat(fd, \"\", AT_EMPTY_PATH)",
          fstatat(fd, "", &st2, AT_EMPTY_PATH) == 0 && st2.st_ino == st.st_ino);
    close(fd);

    fd = open(TEST_FILE, O_RDONLY);
    check("lseek(SEEK_END) = 1000 (_llseek)", lseek(fd, 0, SEEK_END) == 1000);
    check("lseek(SEEK_SET, 10)", lseek(fd, 10, SEEK_SET) == 10);
    errno = 0;
    check("lseek to -1 -> EINVAL", lseek(fd, -11, SEEK_CUR) == -1 && errno == EINVAL);
    close(fd);

    errno = 0;
    check("O_CREAT | O_EXCL on a file -> EEXIST",
          open(TEST_FILE, O_WRONLY | O_CREAT | O_EXCL, 0644) == -1 && errno == EEXIST);
    errno = 0;
    check("O_DIRECTORY on a file -> ENOTDIR",
          open(TEST_FILE, O_RDONLY | O_DIRECTORY) == -1 && errno == ENOTDIR);

    fd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    check("O_DIRECTORY | O_CLOEXEC on /", fd >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC);

    int fd2 = fcntl(fd, F_DUPFD_CLOEXEC, 10);
    check("fcntl(F_DUPFD_CLOEXEC, 10)", fd2 >= 10 && fcntl(fd2, F_GETFD) == FD_CLOEXEC);
    close(fd2);
    close(fd);

    check("unlink", unlink(TEST_FILE) == 0);
}

static void test_paths(void)
{
    char buf[PATH_MAX];

    check("access(\"/bin/sh\", X_OK)", access("/bin/sh", X_OK) == 0);
    check("access(\"/tmp\", R_OK | W_OK)", access("/tmp", R_OK | W_OK) == 0);
    errno = 0;
    check("access(\"/dev/null\", X_OK) -> EACCES", access("/dev/null", X_OK) == -1 && errno == EACCES);
    errno = 0;
    check("access(missing) -> ENOENT", access("/no/such", F_OK) == -1 && errno == ENOENT);

    errno = 0;
    check("readlink(file) -> EINVAL", readlink("/bin/sh", buf, sizeof(buf)) == -1 && errno == EINVAL);
    errno = 0;
    check("readlink(missing) -> ENOENT", readlink("/no/such", buf, sizeof(buf)) == -1 && errno == ENOENT);

    check("realpath(\"/bin/../bin//sh\")",
          realpath("/bin/../bin//sh", buf) && strcmp(buf, "/bin/sh") == 0);

    check("chdir(\"/bin\") + getcwd", chdir("/bin") == 0 && getcwd(buf, sizeof(buf)) &&
          strcmp(buf, "/bin") == 0);
    check("realpath(\"sh\") from /bin", realpath("sh", buf) && strcmp(buf, "/bin/sh") == 0);
    chdir("/");

    DIR *dir = opendir("/bin");
    int entries = 0, found_sh = 0;
    struct dirent *de;

    while (dir && (de = readdir(dir)) != NULL)
    {
        entries++;
        found_sh |= strcmp(de->d_name, "sh") == 0 && de->d_type == DT_REG;
    }

    check("opendir/readdir(\"/bin\") finds sh", dir && entries > 10 && found_sh);

    if (dir)
        closedir(dir);

    check("umask(027) returns 022", umask(027) == 022);
    check("umask(022) returns 027", umask(022) == 027);
}

static void test_ids(void)
{
    struct utsname u;

    check("uname: RoxyOS on " MACHINE "", uname(&u) == 0 && strcmp(u.sysname, "RoxyOS") == 0 &&
          strcmp(u.machine, MACHINE) == 0);
    check("getuid/geteuid = 0", getuid() == 0 && geteuid() == 0);
    check("getgid/getegid = 0", getgid() == 0 && getegid() == 0);
    check("getpgrp = getpgid(0)", getpgrp() == getpgid(0));
}

static void test_wait(void)
{
    int status = -1;
    pid_t self = getpid();
    pid_t pid = fork();

    if (pid == 0)
        _exit(getppid() == self ? 3 : 4);

    check("waitpid: WIFEXITED, code 3 (getppid ok)", waitpid(pid, &status, 0) == pid &&
          WIFEXITED(status) && WEXITSTATUS(status) == 3);

    pid = fork();

    if (pid == 0)
    {
        for (;;)
            pause();
    }

    usleep(30000);
    kill(pid, SIGTERM);

    struct rusage ru;

    memset(&ru, 0xFF, sizeof(ru));
    check("wait4: WIFSIGNALED, SIGTERM", wait4(pid, &status, 0, &ru) == pid &&
          WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM && !WIFEXITED(status));
    check("wait4: rusage filled (zeros)", ru.ru_utime.tv_sec == 0 && ru.ru_maxrss == 0);

    pid = fork();

    if (pid == 0)
    {
        raise(SIGUSR1);
        _exit(0);
    }

    check("raise(SIGUSR1) ends the child", waitpid(pid, &status, 0) == pid &&
          WIFSIGNALED(status) && WTERMSIG(status) == SIGUSR1);

    pid = fork();

    if (pid == 0)
    {
        for (;;)
            pause();
    }

    usleep(30000);
    kill(pid, SIGSTOP);
    check("WUNTRACED: WIFSTOPPED, SIGSTOP", waitpid(pid, &status, WUNTRACED) == pid &&
          WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP);
    check("WNOHANG on a stopped child = 0", waitpid(pid, &status, WNOHANG) == 0);
    kill(pid, SIGKILL);
    check("SIGKILL while stopped", waitpid(pid, &status, 0) == pid &&
          WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);

    pid = vfork();

    if (pid == 0)
        _exit(9);

    check("vfork + _exit(9)", pid > 0 && waitpid(pid, &status, 0) == pid &&
          WIFEXITED(status) && WEXITSTATUS(status) == 9);

    errno = 0;
    check("wait with no children -> ECHILD", wait(&status) == -1 && errno == ECHILD);
}

static void on_usr1(int sig)
{
    (void)sig;
}

static void test_signals(void)
{
    struct sigaction sa, old;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_usr1;
    sa.sa_flags = SA_RESTART;
    check("sigaction(SIGUSR1, handler)", sigaction(SIGUSR1, &sa, NULL) == 0);
    check("sigaction reads it back", sigaction(SIGUSR1, NULL, &old) == 0 &&
          old.sa_handler == on_usr1 && (old.sa_flags & SA_RESTART));
    signal(SIGUSR1, SIG_DFL);
    errno = 0;
    check("sigaction(SIGKILL) -> EINVAL", sigaction(SIGKILL, &sa, NULL) == -1 && errno == EINVAL);

    sigset_t set, cur;

    sigemptyset(&set);
    sigaddset(&set, SIGUSR2);
    check("sigprocmask(SIG_BLOCK, USR2)", sigprocmask(SIG_BLOCK, &set, NULL) == 0);
    check("sigprocmask reads USR2 back", sigprocmask(SIG_SETMASK, NULL, &cur) == 0 &&
          sigismember(&cur, SIGUSR2) && !sigismember(&cur, SIGUSR1));
    sigprocmask(SIG_UNBLOCK, &set, NULL);
    check("SIG_UNBLOCK clears it", sigprocmask(SIG_SETMASK, NULL, &cur) == 0 &&
          !sigismember(&cur, SIGUSR2));

    /* An ignored signal leaves the child running; it is inherited by fork. */
    signal(SIGTERM, SIG_IGN);

    int status;
    pid_t pid = fork();

    if (pid == 0)
    {
        for (;;)
            pause();
    }

    signal(SIGTERM, SIG_DFL);
    usleep(30000);
    kill(pid, SIGTERM);
    usleep(30000);
    check("SIG_IGN: SIGTERM is ignored", waitpid(pid, &status, WNOHANG) == 0);
    kill(pid, SIGKILL);
    check("SIGKILL still ends it", waitpid(pid, &status, 0) == pid &&
          WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
}

static void test_time(void)
{
    struct timespec ts, res;
    struct timeval tv;

    check("clock_gettime(REALTIME) ~ time()", clock_gettime(CLOCK_REALTIME, &ts) == 0 &&
          llabs((long long)ts.tv_sec - time(NULL)) <= 1 && ts.tv_nsec >= 0 && ts.tv_nsec < 1000000000);
    check("gettimeofday ~ time()", gettimeofday(&tv, NULL) == 0 &&
          llabs((long long)tv.tv_sec - time(NULL)) <= 1 && tv.tv_usec < 1000000);
    check("clock_getres(MONOTONIC) = 1 ms", clock_getres(CLOCK_MONOTONIC, &res) == 0 &&
          res.tv_sec == 0 && res.tv_nsec == 1000000);
    errno = 0;
    check("clock_gettime(bad clock) -> EINVAL", clock_gettime(99, &ts) == -1 && errno == EINVAL);

    long long t0 = mono_ms();
    struct timespec nap = { 0, 120 * 1000000 };

    check("nanosleep(120 ms)", nanosleep(&nap, NULL) == 0);

    long long slept = mono_ms() - t0;

    check("MONOTONIC advanced 120~300 ms", slept >= 120 && slept < 300);

    t0 = mono_ms();
    check("usleep(50000)", usleep(50000) == 0);
    check("... took 50 ms or more", mono_ms() - t0 >= 50);

    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_nsec += 80 * 1000000;

    if (ts.tv_nsec >= 1000000000)
    {
        ts.tv_nsec -= 1000000000;
        ts.tv_sec++;
    }

    t0 = mono_ms();
    check("clock_nanosleep(TIMER_ABSTIME, +80 ms)",
          clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == 0);

    slept = mono_ms() - t0;
    check("... woke after 70~200 ms", slept >= 70 && slept < 200);

    errno = 0;
    nap.tv_nsec = 1000000000;
    check("nanosleep(tv_nsec = 1e9) -> EINVAL", nanosleep(&nap, NULL) == -1 && errno == EINVAL);

    char buf[32];
    time_t now = time(NULL);

    check("strftime(localtime(now))",
          strftime(buf, sizeof(buf), "%Y-%m-%d", localtime(&now)) == 10 && buf[0] == '2');
}

int main(void)
{
    test_stat();
    test_paths();
    test_ids();
    test_wait();
    test_signals();
    test_time();

    printf("%d failure(s)\n", failures);

    return failures ? 1 : 0;
}
