#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <gnu/libc-version.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <regex.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

/* A program linked dynamically against glibc, and the system calls that glibc uses where musl does not. */

static int failures;

static void check(const char *what, int ok)
{
    printf("%-56s %s\n", what, ok ? "ok" : "FAIL");
    fflush(stdout);
    failures += !ok;
}

static __thread int per_thread = 7;

static void *worker(void *arg)
{
    /* Its own TLS and its own malloc arena. */
    char *p[200];
    long ok = per_thread == 7;

    per_thread = (int)(long)arg;

    for (int i = 0; i < 200; i++)
    {
        p[i] = malloc((size_t)i * 37 + 1);
        memset(p[i], i, (size_t)i * 37 + 1);
    }

    for (int i = 0; i < 200; i++)
    {
        ok &= p[i][i * 37] == (char)i;
        free(p[i]);
    }

    return (void *)(ok && per_thread == (int)(long)arg);
}

static void library(void)
{
    char buf[64];

    printf("glibc %s\n", gnu_get_libc_version());

    snprintf(buf, sizeof(buf), "%.3Lf %a %'d", 1.0L / 3, 0.5, 1234);
    check("printf: long double, %a", !strcmp(buf, "0.333 0x1p-1 1234"));

    void *m = dlopen("libm.so.6", RTLD_NOW);
    double (*f)(double) = m ? (double (*)(double))dlsym(m, "cbrt") : 0;

    check("dlopen(libm.so.6), dlsym", f && fabs(f(27.0) - 3.0) < 1e-12);
    check("  a missing library", !dlopen("libnone.so.1", RTLD_NOW) && strstr(dlerror(), "libnone.so.1"));

    regex_t re;

    check("regcomp, regexec", regcomp(&re, "^[a-z]+([0-9]+)$", REG_EXTENDED) == 0 && regexec(&re, "abc123", 0, 0, 0) == 0 &&
          regexec(&re, "123", 0, 0, 0) == REG_NOMATCH);
    regfree(&re);

    pthread_t t[4];
    long ok = 1;

    for (long i = 0; i < 4; i++)
        pthread_create(&t[i], 0, worker, (void *)(i + 100));

    for (int i = 0; i < 4; i++)
    {
        void *r = 0;

        pthread_join(t[i], &r);
        ok &= (long)r;
    }

    check("4 threads: TLS and malloc", ok && per_thread == 7);

    FILE *p = popen("echo from a shell", "r");

    check("popen", p && fgets(buf, sizeof(buf), p) && !strcmp(buf, "from a shell\n") && pclose(p) == 0);
    check("system", WEXITSTATUS(system("exit 3")) == 3);
}

static void memory(void)
{
    /* Large blocks are mapped: realloc is mremap. */
    size_t size = 300000;
    unsigned char *p = malloc(size);

    memset(p, 0x5A, size);

    for (int i = 0; i < 4; i++)
    {
        void *in_the_way = mmap(0, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

        size *= 2;
        p = realloc(p, size);
        p[size - 1] = 1;
        munmap(in_the_way, 4096);
    }

    int ok = 1;

    for (int i = 0; i < 300000; i++)
        ok &= p[i] == 0x5A;

    check("realloc of a large block", ok && p[300000 + 4096] == 0);
    free(p);

    p = mmap(0, 4 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    p[0] = 1;
    p[2 * 4096] = 3;
    check("mremap, shorter", mremap(p, 4 * 4096, 3 * 4096, 0) == p);
    mmap(p + 3 * 4096, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    errno = 0;
    check("  no room and may not move: ENOMEM", mremap(p, 3 * 4096, 8 * 4096, 0) == MAP_FAILED && errno == ENOMEM);

    unsigned char *q = mremap(p, 3 * 4096, 8 * 4096, MREMAP_MAYMOVE);

    check("  moved, with its pages", q != MAP_FAILED && q != p && q[0] == 1 && q[2 * 4096] == 3 && q[7 * 4096] == 0);
    errno = 0;
    check("  nothing is left behind", msync(p, 4096, MS_ASYNC) == -1 && errno == ENOMEM);
}

static void at_calls(void)
{
    struct stat st;
    char buf[8] = "";

    mkdir("/tmp/g", 0755);

    int dir = open("/tmp/g", O_RDONLY | O_DIRECTORY);
    int fd = openat(dir, "one", O_RDWR | O_CREAT, 0644);

    check("openat in an open directory", fd >= 0 && write(fd, "1", 1) == 1 && stat("/tmp/g/one", &st) == 0);
    check("mkdirat, fstatat", mkdirat(dir, "sub", 0755) == 0 && fstatat(dir, "sub", &st, 0) == 0 && S_ISDIR(st.st_mode));
    check("renameat", renameat(dir, "one", dir, "sub/two") == 0 && faccessat(dir, "sub/two", R_OK, 0) == 0);

    close(openat(dir, "three", O_WRONLY | O_CREAT, 0644));
    errno = 0;
    check("renameat2(RENAME_NOREPLACE)", renameat2(dir, "three", dir, "sub/two", RENAME_NOREPLACE) == -1 && errno == EEXIST);
    check("dup3", dup3(fd, 9, O_CLOEXEC) == 9 && fcntl(9, F_GETFD) == FD_CLOEXEC && pread(9, buf, 1, 0) == 1 && buf[0] == '1');
    check("unlinkat", unlinkat(dir, "three", 0) == 0 && unlinkat(dir, "sub/two", 0) == 0 && unlinkat(dir, "sub", AT_REMOVEDIR) == 0);
    close(9);
    close(fd);
    close(dir);
    check("  all gone", rmdir("/tmp/g") == 0);
}

static volatile int got;

static void on_signal(int sig)
{
    got = sig;
}

static void waiting(void)
{
    int fds[2];
    fd_set r, w;
    struct timeval tv = { 0, 20000 };
    struct timespec ts = { 0, 20000000 };

    if (pipe(fds))
        return;

    FD_ZERO(&r);
    FD_SET(fds[0], &r);
    check("select: times out", select(fds[0] + 1, &r, 0, 0, &tv) == 0 && !FD_ISSET(fds[0], &r));

    FD_ZERO(&w);
    FD_SET(fds[0], &r);
    FD_SET(fds[1], &w);
    check("  a pipe can be written", select(fds[1] + 1, &r, &w, 0, 0) == 1 && FD_ISSET(fds[1], &w) && !FD_ISSET(fds[0], &r));
    (void)!write(fds[1], "x", 1);
    FD_SET(fds[0], &r);
    check("  and read", pselect(fds[0] + 1, &r, 0, 0, &ts, 0) == 1 && FD_ISSET(fds[0], &r));

    /* A blocked, pending signal is let in for as long as ppoll waits. */
    sigset_t block, old, none;

    signal(SIGUSR1, on_signal);
    sigemptyset(&none);
    sigemptyset(&block);
    sigaddset(&block, SIGUSR1);
    sigprocmask(SIG_BLOCK, &block, &old);
    raise(SIGUSR1);
    errno = 0;
    check("ppoll with a signal mask", !got && ppoll(0, 0, 0, &none) == -1 && errno == EINTR && got == SIGUSR1);
    sigprocmask(SIG_SETMASK, 0, &block);
    check("  the old mask is back", sigismember(&block, SIGUSR1) == 1);
    sigprocmask(SIG_SETMASK, &old, 0);
    close(fds[0]);
    close(fds[1]);
}

static void children(void)
{
    siginfo_t si;
    pid_t pid = fork();

    if (pid == 0)
        _exit(42);

    check("waitid(WNOWAIT)", waitid(P_PID, (id_t)pid, &si, WEXITED | WNOWAIT) == 0 && si.si_pid == pid &&
          si.si_code == CLD_EXITED && si.si_status == 42 && si.si_signo == SIGCHLD);
    check("  the child is still there", waitid(P_ALL, 0, &si, WEXITED) == 0 && si.si_pid == pid);
    errno = 0;
    check("  and now is not", waitid(P_ALL, 0, &si, WEXITED) == -1 && errno == ECHILD);

    if ((pid = fork()) == 0)
        for (;;)
            pause();

    kill(pid, SIGSTOP);
    check("  a stopped child", waitid(P_PID, (id_t)pid, &si, WSTOPPED) == 0 && si.si_code == CLD_STOPPED &&
          si.si_status == SIGSTOP);
    kill(pid, SIGKILL);
    check("  a killed one", waitid(P_PID, (id_t)pid, &si, WEXITED) == 0 && si.si_code == CLD_KILLED &&
          si.si_status == SIGKILL);
}

static void limits(void)
{
    struct rlimit rl;
    struct rusage ru;
    cpu_set_t cpus;

    check("getrlimit(RLIMIT_STACK)", getrlimit(RLIMIT_STACK, &rl) == 0 && rl.rlim_cur >= 1024 * 1024);
    check("getrusage", getrusage(RUSAGE_SELF, &ru) == 0);
    check("sched_getaffinity", sched_getaffinity(0, sizeof(cpus), &cpus) == 0 && CPU_COUNT(&cpus) >= 1);

    pthread_attr_t attr;
    void *stack;
    size_t size;
    char here;

    /* glibc reads /proc/self/maps for this. */
    check("pthread_getattr_np: the main stack", pthread_getattr_np(pthread_self(), &attr) == 0 &&
          pthread_attr_getstack(&attr, &stack, &size) == 0 && (char *)stack <= &here && &here < (char *)stack + size);
}

int main(void)
{
    library();
    memory();
    at_calls();
    waiting();
    children();
    limits();

    printf("%d failure(s)\n", failures);

    return failures != 0;
}
