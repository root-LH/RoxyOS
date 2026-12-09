#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>

/*
 * Kernel support for compilers (ROADMAP 6.5 B): growing user stack, FPU
 * and SSE state per process, exec with an environment and large argument
 * lists, stat times, isatty and access.
 *
 * Also runs as its own helper child: systest --env / --env-explicit /
 * --count / --cw.
 */

static int failures;

static void check(const char *what, int ok)
{
    printf("%-36s %s\n", what, ok ? "ok" : "FAIL");

    if (!ok)
        failures++;
}

/* Runs argv[0] (a path) and returns its exit status, or -1. */
static int run(char *const argv[])
{
    int pid = fork();

    if (pid == 0)
    {
        exec(argv[0], argv);
        _exit(99);
    }

    int status;

    return pid > 0 && waitpid(pid, &status, 0) == pid ? WEXITCODE(status) : -1;
}

/* ------------------------------------------------------------------ */
/* Stack                                                               */
/* ------------------------------------------------------------------ */

/* Each level keeps 4 KB live on the stack. */
static int deep(int n)
{
    volatile char page[4096];

    page[0] = (char)n;
    page[4095] = (char)(n >> 8);

    if (n == 0)
        return 0;

    return deep(n - 1) + page[0] - (char)n + 1;
}

static int forever(int n)
{
    volatile char page[4096];

    page[0] = (char)n;

    if (n < 0)
        return 0;   /* never: n only grows */

    return forever(n + 1) + page[0];
}

/* A big array the program never touched: the kernel grows the stack to copy into it. */
static int read_into_untouched_stack(void)
{
    char buf[512 * 1024];
    int fd = open("/bin/systest", O_RDONLY);

    if (fd < 0)
        return 0;

    /* The far end of buf, about 512 KB below the stack pointer of the caller. */
    int n = read(fd, buf, 16);

    close(fd);

    return n == 16 && memcmp(buf, "\177ELF", 4) == 0;
}

static void test_stack(void)
{
    check("1500 x 4 KB frames (6 MB stack)", deep(1500) == 1500);
    check("read() into untouched stack", read_into_untouched_stack());

    int pid = fork();

    if (pid == 0)
    {
        forever(0);
        _exit(0);
    }

    int status = 0;

    waitpid(pid, &status, 0);
    check("past 8 MB: killed, not hung", status != 0);
}

/* ------------------------------------------------------------------ */
/* FPU and SSE                                                         */
/* ------------------------------------------------------------------ */

/*
 * A long x87 loop with values living in registers across timer
 * preemptions. Returns a checksum that only matches if the registers
 * survived every switch. Not inlined: the x87 keeps 80-bit intermediates,
 * so differently compiled copies could round differently.
 */
static __attribute__((noinline)) double x87_work(double seed)
{
    double a = seed, b = 1.0 / seed, sum = 0;

    for (int i = 0; i < 3000000; i++)
    {
        a = a * 1.0000001 + b;
        b = b * 0.9999999;
        sum += a - b;
    }

    return sum;
}

/*
 * xmm0..xmm2 hold a pattern while the loop spins (long enough to be
 * preempted several times); 1 if it is unchanged afterwards.
 */
static int sse_survives(unsigned int pattern)
{
    unsigned int in[4] __attribute__((aligned(16))) = { pattern, ~pattern, pattern * 3, pattern ^ 0x5A5A5A5A };
    unsigned int out[12] __attribute__((aligned(16)));

    __asm__ volatile(
        "movaps (%0), %%xmm0\n\t"
        "movaps %%xmm0, %%xmm1\n\t"
        "movaps %%xmm0, %%xmm2\n\t"
        : : "r"(in) : "memory");

    for (volatile int i = 0; i < 100000000; i++)
        ;

    __asm__ volatile(
        "movaps %%xmm0, (%0)\n\t"
        "movaps %%xmm1, 16(%0)\n\t"
        "movaps %%xmm2, 32(%0)\n\t"
        : : "r"(out) : "memory");

    for (int r = 0; r < 3; r++)
    {
        if (memcmp(out + 4 * r, in, sizeof(in)) != 0)
            return 0;
    }

    return 1;
}

/* The exact bits of a double. */
static unsigned long long bits_of(double d)
{
    union { double d; unsigned long long u; } v = { d };

    return v.u;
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

static void test_fpu(void)
{
    check("new process: default control word", fpu_control_word() == 0x037F);

    /* Reference results, computed alone. */
    unsigned long long expect[4];

    for (int n = 0; n < 4; n++)
        expect[n] = bits_of(x87_work(1.5 + n));

    /*
     * Three children and this process at once (fork, so they start
     * together): SSE first, then x87, each with its own values. Without
     * per-process FPU state these come out wrong.
     */
    int pids[3];

    for (int n = 0; n < 3; n++)
    {
        pids[n] = fork();

        if (pids[n] == 0)
        {
            int ok = sse_survives(0x1234567u * (unsigned)(n + 1));

            ok &= bits_of(x87_work(1.5 + n)) == expect[n];
            _exit(ok ? 0 : 1);
        }
    }

    int sse_ok = sse_survives(0xCAFEF00Du);
    int x87_ok = bits_of(x87_work(4.5)) == expect[3];
    int all = 1;

    for (int n = 0; n < 3; n++)
    {
        int status = -1;

        waitpid(pids[n], &status, 0);
        all &= status == 0;
    }

    check("x87 + SSE in 3 children at once", all);
    check("x87 + SSE in the parent meanwhile", sse_ok && x87_ok);

    /* A forked child inherits the parent's FPU state (here: rounding toward zero). */
    set_fpu_control_word(0x0F7F);

    int pid = fork();

    if (pid == 0)
        _exit(fpu_control_word() == 0x0F7F ? 0 : 1);

    int status = -1;

    waitpid(pid, &status, 0);
    check("fork copies FPU state", status == 0 && fpu_control_word() == 0x0F7F);

    /* exec starts over with a clean state. */
    char *argv[] = { "/bin/systest", "--cw", NULL };
    check("exec resets FPU state", run(argv) == 0);

    set_fpu_control_word(0x037F);
}

/* ------------------------------------------------------------------ */
/* exec, environment, arguments                                        */
/* ------------------------------------------------------------------ */

static void test_exec(void)
{
    setenv("SYSTEST_VAR", "hello world", 1);

    char *env_argv[] = { "/bin/systest", "--env", NULL };
    check("child sees the environment", run(env_argv) == 0);

    /* execve with an explicit environment */
    int pid = fork();

    if (pid == 0)
    {
        char *envp[] = { "SYSTEST_VAR=explicit", NULL };
        char *argv[] = { "/bin/systest", "--env-explicit", NULL };

        execve(argv[0], argv, envp);
        _exit(99);
    }

    int status = -1;
    waitpid(pid, &status, 0);
    check("execve with its own envp", status == 0);

    /* PATH search */
    pid = fork();

    if (pid == 0)
    {
        char *argv[] = { "args", "x", NULL };

        setenv("PATH", "/nowhere::/bin", 1);
        close(STDOUT_FILENO);       /* args prints its arguments */
        execvp("args", argv);
        _exit(99);
    }

    waitpid(pid, &status, 0);
    check("execvp searches $PATH", status == 0);

    char *old_path = getenv("PATH") ? strdup(getenv("PATH")) : NULL;

    setenv("PATH", "/nowhere", 1);
    char *missing[] = { "args", NULL };
    check("execvp not in $PATH -> ENOENT", execvp("args", missing) == -1 && errno == ENOENT);

    if (old_path)
        setenv("PATH", old_path, 1);

    /* 600 arguments of 100 bytes: 60 KB, more than the old 16 x 1 KB limit */
    static char strings[600][101];
    static char *many[603];

    many[0] = "/bin/systest";
    many[1] = "--count";

    for (int i = 0; i < 600; i++)
    {
        memset(strings[i], 'a' + i % 26, 100);
        many[i + 2] = strings[i];
    }

    many[602] = NULL;
    check("exec with 600 x 100-byte args", run(many) == 0);

    /* Over EXEC_MAX_ARGLEN: E2BIG, and this process keeps running. */
    static char huge[EXEC_MAX_ARGLEN + 16];
    char *big[] = { "/bin/systest", huge, NULL };

    memset(huge, 'x', sizeof(huge) - 1);
    check("over 128 KB of args -> E2BIG", exec(big[0], big) == -1 && errno == E2BIG);
}

/* ------------------------------------------------------------------ */
/* stat times, isatty, access                                          */
/* ------------------------------------------------------------------ */

static void test_files(void)
{
    struct stat st, st2;
    time_t now = time(NULL);
    int fd = open("/tmp/systest.t", O_WRONLY | O_CREAT | O_TRUNC);

    write(fd, "x", 1);
    check("new file mtime = now",
          fstat(fd, &st) == 0 && st.st_mtime >= now - 2 && st.st_mtime <= now + 2);
    check("ctime >= mtime", st.st_ctime >= st.st_mtime);

    sleep(2);
    write(fd, "y", 1);
    check("write moves mtime", fstat(fd, &st2) == 0 && st2.st_mtime >= st.st_mtime + 1);

    sleep(1);
    close(fd);
    check("stat() sees the same time", stat("/tmp/systest.t", &st) == 0 &&
                                       st.st_mtime == st2.st_mtime);

    struct stat dir;
    check("directory mtime follows entries", stat("/tmp", &dir) == 0 &&
                                             dir.st_mtime >= now - 2);

    check("/bin/sh has a time", stat("/bin/sh", &st) == 0 && st.st_mtime > 1600000000);

    fd = open("/tmp/systest.t", O_RDONLY);
    errno = 0;
    check("isatty(file) = 0, ENOTTY", isatty(fd) == 0 && errno == ENOTTY);
    close(fd);
    check("isatty(bad fd) = 0, EBADF", isatty(42) == 0 && errno == EBADF);

    int fds[2];
    pipe(fds);
    check("isatty(pipe) = 0", isatty(fds[0]) == 0);
    close(fds[0]);
    close(fds[1]);

    fd = open("/dev/tty", O_RDWR);
    check("isatty(/dev/tty) = 1", isatty(fd) == 1);
    close(fd);

    check("access F_OK", access("/bin/sh", F_OK) == 0);
    check("access missing -> ENOENT", access("/nope", F_OK) == -1 && errno == ENOENT);
    check("access X_OK on a device -> EACCES", access("/dev/null", X_OK) == -1 && errno == EACCES);
    check("access R_OK|W_OK", access("/tmp", R_OK | W_OK) == 0);

    unlink("/tmp/systest.t");
}

int main(int argc, char **argv, char **envp)
{
    if (argc > 1 && strcmp(argv[1], "--env") == 0)
    {
        const char *v = getenv("SYSTEST_VAR");
        int in_envp = 0;

        for (char **e = envp; e && *e; e++)
            in_envp |= strcmp(*e, "SYSTEST_VAR=hello world") == 0;

        return v && strcmp(v, "hello world") == 0 && in_envp && environ == envp ? 0 : 1;
    }

    if (argc > 1 && strcmp(argv[1], "--env-explicit") == 0)
    {
        const char *v = getenv("SYSTEST_VAR");

        return v && strcmp(v, "explicit") == 0 && !getenv("PATH") ? 0 : 1;
    }

    if (argc > 1 && strcmp(argv[1], "--count") == 0)
    {
        for (int i = 2; i < argc; i++)
        {
            if (strlen(argv[i]) != 100 || argv[i][0] != 'a' + (i - 2) % 26)
                return 1;
        }

        return argc == 602 ? 0 : 2;
    }

    if (argc > 1 && strcmp(argv[1], "--cw") == 0)
        return fpu_control_word() == 0x037F ? 0 : 1;

    check("stdout is the console", isatty(STDOUT_FILENO) == 1);

    test_stack();
    test_fpu();
    test_exec();
    test_files();

    printf("%s: %d failure(s)\n", failures ? "FAILED" : "PASSED", failures);

    return failures ? 1 : 0;
}
