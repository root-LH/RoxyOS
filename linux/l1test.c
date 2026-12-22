/*
 * ROADMAP 10 L1: what a static musl program needs from the kernel, one
 * check per line. Built against musl (not RoxyOS libc): every call here
 * goes to the Linux system call ABI (i386, or x86-64 when built -m64).
 *
 *   TLS        set_thread_area and %gs (x86-64: arch_prctl, the FS base), __thread, errno
 *   startup    set_tid_address, auxv (AT_RANDOM, AT_PHDR for PT_TLS)
 *   stdio      writev, readv, ioctl(TIOCGWINSZ) for isatty
 *   memory     brk and anonymous mmap2/munmap behind malloc
 *   exit       exit_group
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <sys/auxv.h>
#include <pthread.h>
#include <signal.h>
#include <sys/wait.h>

static int failures;

static void check(const char *what, int ok)
{
    printf("%-44s %s\n", what, ok ? "ok" : "FAIL");
    failures += !ok;
}

static __thread int tls_counter = 42;   /* .tdata */
static __thread char tls_zeroed[100];   /* .tbss */

static void test_tls(void)
{
#ifdef __x86_64__
    void *self;

    __asm__ volatile("mov %%fs:0, %0" : "=r"(self));
    check("%fs:0 is the thread pointer", self == (void *)pthread_self());
#else
    unsigned short gs;

    __asm__ volatile("mov %%gs, %0" : "=r"(gs));
    check("%gs is a TLS entry (6..8, ring 3)", (gs & 3) == 3 && (gs >> 3) >= 6 && (gs >> 3) <= 8);
#endif
    check("__thread initialized from .tdata", tls_counter == 42);

    int zero = 1;
    for (size_t i = 0; i < sizeof(tls_zeroed); i++)
        zero &= tls_zeroed[i] == 0;
    check("__thread .tbss is zero", zero);

    tls_counter++;
    check("__thread write sticks", tls_counter == 43);

    errno = 0;
    check("errno (TLS) set by a failing call", close(-1) == -1 && errno == EBADF);
}

static void test_auxv(void)
{
    check("getauxval(AT_PAGESZ) = 4096", getauxval(AT_PAGESZ) == 4096);
    check("getauxval(AT_RANDOM) set", getauxval(AT_RANDOM) != 0);
    check("getpid() > 0", getpid() > 0);
}

static void test_io(void)
{
    int fds[2];

    check("pipe", pipe(fds) == 0);

    struct iovec out[3] = {
        { "wri", 3 }, { "", 0 }, { "tev!", 4 },
    };
    check("writev 3 buffers -> 7 bytes", writev(fds[1], out, 3) == 7);

    char a[4] = {0}, b[8] = {0};
    struct iovec in[2] = { { a, 3 }, { b, sizeof(b) } };
    check("readv splits into 3 + 4", readv(fds[0], in, 2) == 7 &&
                                     memcmp(a, "wri", 3) == 0 && memcmp(b, "tev!", 4) == 0);

    errno = 0;
    check("isatty(pipe) = 0, ENOTTY", isatty(fds[0]) == 0 && errno == ENOTTY);
    close(fds[0]);
    close(fds[1]);

    int tty = open("/dev/tty", O_RDWR);
    struct winsize ws;
    check("ioctl(tty, TIOCGWINSZ) = 80x25", tty >= 0 && ioctl(tty, TIOCGWINSZ, &ws) == 0 &&
                                            ws.ws_col == 80 && ws.ws_row == 25);
    check("isatty(/dev/tty) = 1", isatty(tty) == 1);
    close(tty);
}

static void test_memory(void)
{
    /* Small blocks: the brk heap. */
    char *small[64];
    int ok = 1;

    for (int i = 0; i < 64; i++)
    {
        small[i] = malloc(100 + i);
        ok &= small[i] != NULL;
        if (small[i])
            memset(small[i], i, 100 + i);
    }

    for (int i = 0; i < 64 && ok; i++)
        ok &= small[i][99 + i] == (char)i;

    check("64 small mallocs keep their data", ok);

    for (int i = 0; i < 64; i++)
        free(small[i]);

    /* A big block: musl maps it on its own (mmap2), and unmaps it on free. */
    size_t big_len = 4 * 1024 * 1024;
    unsigned char *big = malloc(big_len);

    check("malloc(4 MB)", big != NULL);

    if (big)
    {
        memset(big, 0xA5, big_len);
        check("4 MB block is usable end to end", big[0] == 0xA5 && big[big_len - 1] == 0xA5);
        free(big);
    }

    /* mmap directly. */
    unsigned char *m = mmap(NULL, 3 * 4096 + 5, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check("mmap anonymous", m != MAP_FAILED && ((unsigned long)m & 4095) == 0);

    if (m != MAP_FAILED)
    {
        check("mmap memory is zeroed", m[0] == 0 && m[4 * 4096 - 1] == 0);
        m[5000] = 7;
        check("mmap memory is writable", m[5000] == 7);

        unsigned char *f = mmap(m + 4096, 4096, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        check("MAP_FIXED replaces a page with zeros", f == m + 4096 && m[5000] == 0);
        check("munmap", munmap(m, 4 * 4096) == 0);
    }

    void *hinted = mmap((void *)0x50000000, 8192, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check("mmap takes a free hint", hinted == (void *)0x50000000);
    munmap(hinted, 8192);

    errno = 0;
    int fd = open("/dev/tty", O_RDONLY);
    check("mmap of a device -> ENODEV (files: l5test)",
          mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0) == MAP_FAILED && errno == ENODEV);
    close(fd);

    errno = 0;
    check("mmap length 0 -> EINVAL",
          mmap(NULL, 0, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == MAP_FAILED &&
          errno == EINVAL);
}

static void test_stdio(void)
{
    char buf[64];

    snprintf(buf, sizeof(buf), "%d %s %.3f %llx", -12, "str", 2.5, 0x123456789abcULL);
    check("snprintf with float and long long", strcmp(buf, "-12 str 2.500 123456789abc") == 0);
    check("strtod", strtod("3.25e2", NULL) == 325.0);
}

#ifndef __x86_64__
/*
 * The syscall instruction is not i386's way in: the x86-64 kernel refuses
 * it (-ENOSYS) where the CPU allows it in 32-bit code, else it is SIGILL.
 */
static void test_syscall_insn(void)
{
    int status = -1;
    pid_t pid = fork();

    if (pid == 0)
    {
        int r = 20;     /* getpid */

        __asm__ volatile("syscall" : "+a"(r) : : "ecx", "edx", "memory");
        _exit(r == -ENOSYS ? 42 : 1);
    }

    waitpid(pid, &status, 0);
    check("syscall in 32-bit code: ENOSYS or SIGILL",
          (WIFEXITED(status) && WEXITSTATUS(status) == 42) ||
          (WIFSIGNALED(status) && WTERMSIG(status) == SIGILL));
}
#endif

int main(void)
{
    test_tls();
    test_auxv();
    test_io();
    test_memory();
    test_stdio();
#ifndef __x86_64__
    test_syscall_insn();
#endif

    printf("%d failure(s)\n", failures);

    /* Returning from main: exit -> stdio flush -> exit_group. */
    return failures ? 1 : 0;
}
