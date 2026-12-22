#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include "arch.h"

#define SELF     LINUX_DIR "/l5test"
#define SELF_LEN ((ssize_t)sizeof(SELF) - 1)

/*
 * L5a: /dev/urandom and getrandom, /proc/self/exe, mprotect and the
 * protection bits of mmap, file mappings (l9test has the shared ones).
 */

static int failures;

static void check(const char *what, int ok)
{
    printf("%-52s %s\n", what, ok ? "ok" : "FAIL");
    failures += !ok;
}

/* ------------------------------------------------------------------ */

static void random_tests(void)
{
    unsigned char a[32], b[32], zero[32] = { 0 };
    int fd = open("/dev/urandom", O_RDWR);

    check("open /dev/urandom", fd >= 0);
    check("read 32 bytes", read(fd, a, sizeof(a)) == 32 && read(fd, b, sizeof(b)) == 32);
    check("not zeros, two reads differ", memcmp(a, zero, 32) != 0 && memcmp(a, b, 32) != 0);
    check("write stirs the pool (accepted)", write(fd, "seed", 4) == 4);
    close(fd);

    fd = open("/dev/random", O_RDONLY);
    check("/dev/random reads without blocking", fd >= 0 && read(fd, a, 16) == 16);
    close(fd);

    memset(a, 0, sizeof(a));
    check("getrandom 32", getrandom(a, 32, 0) == 32 && memcmp(a, zero, 32) != 0);
    check("getrandom GRND_NONBLOCK", getrandom(b, 8, GRND_NONBLOCK) == 8);
    errno = 0;
    check("getrandom bad flags -> EINVAL", getrandom(b, 8, 0x80) == -1 && errno == EINVAL);
    errno = 0;
    check("getrandom bad buffer -> EFAULT", getrandom((void *)16, 8, 0) == -1 && errno == EFAULT);

    /* Bytes look uniform-ish: 4096 of them, each bit set about half the time. */
    static unsigned char big[4096];
    int ones = 0;

    getrandom(big, sizeof(big), 0);
    for (size_t i = 0; i < sizeof(big); i++)
        for (int bit = 0; bit < 8; bit++)
            ones += (big[i] >> bit) & 1;
    check("bit balance of 4096 bytes within 2%", ones > 16384 - 330 && ones < 16384 + 330);
}

/* ------------------------------------------------------------------ */

static void proc_tests(const char *argv0)
{
    char buf[128];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf));

    check("readlink /proc/self/exe = " SELF,
          n == SELF_LEN && memcmp(buf, SELF, SELF_LEN) == 0);

    n = readlink("/proc/self/exe", buf, 6);
    check("... truncated to the buffer, no NUL", n == 6 && memcmp(buf, SELF, 6) == 0);

    chdir("/proc/self");
    n = readlink("exe", buf, sizeof(buf));
    check("... relative path from /proc/self", n == SELF_LEN);
    n = readlinkat(AT_FDCWD, "/proc/self/exe", buf, sizeof(buf));
    check("readlinkat(AT_FDCWD)", n == SELF_LEN);
    chdir("/");

    struct stat a, b;

    check("stat follows it to the program",
          stat("/proc/self/exe", &a) == 0 && stat(SELF, &b) == 0 &&
          a.st_ino == b.st_ino && a.st_size == b.st_size && S_ISREG(a.st_mode));

    int fd = open("/proc/self/exe", O_RDONLY);

    check("open it: the ELF magic", fd >= 0 && read(fd, buf, 4) == 4 && memcmp(buf, "\177ELF", 4) == 0);
    close(fd);

    errno = 0;
    check("readlink of a file -> EINVAL", readlink("/etc/hosts", buf, sizeof(buf)) == -1 && errno == EINVAL);
    errno = 0;
    check("readlink of nothing -> ENOENT", readlink("/nope", buf, sizeof(buf)) == -1 && errno == ENOENT);

    DIR *d = opendir("/proc");
    int self = 0;
    struct dirent *e;

    while (d && (e = readdir(d)))
        self |= strcmp(e->d_name, "self") == 0;
    if (d)
        closedir(d);
    check("ls /proc shows self", self);

    int pid = fork();

    if (pid == 0)
    {
        n = readlink("/proc/self/exe", buf, sizeof(buf));
        _exit(n == SELF_LEN ? 0 : 1);
    }

    int st;

    waitpid(pid, &st, 0);
    check("fork child: same exe", WIFEXITED(st) && WEXITSTATUS(st) == 0);

    pid = fork();

    if (pid == 0)
    {
        execl(LINUX_DIR "/hello", "hello", (char *)0);
        _exit(9);
    }

    waitpid(pid, &st, 0);
    check("exec'ed hello ran", WIFEXITED(st) && WEXITSTATUS(st) == 0);
    (void)argv0;
}

/* ------------------------------------------------------------------ */

static sigjmp_buf jump;
static volatile int fault_code;
static volatile void *fault_addr;

static void on_segv(int sig, siginfo_t *info, void *uc)
{
    (void)sig;
    (void)uc;
    fault_code = info->si_code;
    fault_addr = info->si_addr;
    siglongjmp(jump, 1);
}

/* 1 if writing (write != 0) or reading *p faults. */
static int faults(volatile char *p, int write)
{
    fault_code = 0;

    if (sigsetjmp(jump, 1))
        return 1;

    if (write)
        *p = 1;
    else
        (void)*p;

    return 0;
}

static void protect_tests(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_segv;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);

    char *p = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    check("mmap RW", p != MAP_FAILED && !faults(p, 1) && !faults(p + 4096, 1));
    p[0] = 'x';

    check("mprotect PROT_READ", mprotect(p, 4096, PROT_READ) == 0);
    check("... write faults, SEGV_ACCERR at the address",
          faults(p, 1) && fault_code == SEGV_ACCERR && fault_addr == p);
    check("... reading still works", !faults(p, 0) && p[0] == 'x');
    check("... the next page is still writable", !faults(p + 4096, 1));

    int fds[2];

    pipe(fds);
    write(fds[1], "abc", 3);
    errno = 0;
    check("read() into it -> EFAULT", read(fds[0], p, 3) == -1 && errno == EFAULT);
    close(fds[0]);
    close(fds[1]);

    int pid = fork();

    if (pid == 0)
    {
        signal(SIGSEGV, SIG_DFL);
        p[0] = 'y';     /* read-only in the child too */
        _exit(0);
    }

    int st;

    waitpid(pid, &st, 0);
    check("fork keeps it read-only", WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV);

    check("mprotect PROT_NONE", mprotect(p, 8192, PROT_NONE) == 0);
    check("... reading faults", faults(p + 4096, 0) && fault_code == SEGV_ACCERR);
    check("back to RW, data kept", mprotect(p, 8192, PROT_READ | PROT_WRITE) == 0 &&
          !faults(p, 1) && p[4096] == 1);

    errno = 0;
    /* musl's mprotect() rounds the address down itself: ask the kernel directly. */
    check("mprotect unaligned -> EINVAL",
          syscall(SYS_mprotect, p + 1, 10, PROT_READ) == -1 && errno == EINVAL);
    munmap(p + 4096, 4096);
    errno = 0;
    check("mprotect over a hole -> ENOMEM", mprotect(p, 8192, PROT_READ) == -1 && errno == ENOMEM);
    check("... and nothing changed", !faults(p, 1));
    munmap(p, 4096);

    char *r = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    check("mmap PROT_READ: zeros, writes fault", r != MAP_FAILED && r[0] == 0 && faults(r, 1));
    munmap(r, 4096);

    char *g = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    check("mmap PROT_NONE: reads fault", g != MAP_FAILED && faults(g, 0));
    munmap(g, 4096);

    signal(SIGSEGV, SIG_DFL);
}

/* ------------------------------------------------------------------ */

static void file_tests(void)
{
    static unsigned char data[6000];
    const char *path = "/tmp/l5map.bin";

    for (size_t i = 0; i < sizeof(data); i++)
        data[i] = (unsigned char)(i * 7 + i / 256);

    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);

    write(fd, data, sizeof(data));

    unsigned char *m = mmap(NULL, sizeof(data), PROT_READ, MAP_PRIVATE, fd, 0);

    check("mmap a file", m != MAP_FAILED);
    check("... same bytes", m != MAP_FAILED && memcmp(m, data, sizeof(data)) == 0);
    check("... zeros after the end of the file",
          m != MAP_FAILED && m[6000] == 0 && m[8191] == 0);
    munmap(m, sizeof(data));

    m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 4096);
    check("offset 1 page", m != MAP_FAILED && memcmp(m, data + 4096, 6000 - 4096) == 0);

    m[0] ^= 0xFF;

    unsigned char c;

    lseek(fd, 4096, SEEK_SET);
    read(fd, &c, 1);
    check("MAP_PRIVATE write does not reach the file", c == data[4096]);
    munmap(m, 4096);

    m = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
    check("MAP_SHARED read-only", m != MAP_FAILED && m[100] == data[100]);
    munmap(m, 4096);

    close(fd);

    fd = open(path, O_RDONLY);
    errno = 0;
    check("MAP_SHARED + PROT_WRITE, read-only fd -> EACCES",
          mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) == MAP_FAILED && errno == EACCES);
    close(fd);

    fd = open(path, O_WRONLY);
    errno = 0;
    check("write-only fd -> EACCES",
          mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0) == MAP_FAILED && errno == EACCES);
    close(fd);

    fd = open("/dev/tty", O_RDONLY);
    errno = 0;
    check("a device -> ENODEV",
          mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0) == MAP_FAILED && errno == ENODEV);
    close(fd);

    errno = 0;
    check("bad fd -> EBADF",
          mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, 77, 0) == MAP_FAILED && errno == EBADF);

    /* The program file itself, as a dynamic loader maps it. */
    fd = open("/proc/self/exe", O_RDONLY);
    m = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
    check("map /proc/self/exe: ELF header", m != MAP_FAILED && memcmp(m, "\177ELF", 4) == 0);
    close(fd);
    check("mapping outlives close()", m != MAP_FAILED && m[4] == sizeof(long) / 4);     /* ELFCLASS32 = 1, 64 = 2 */
    munmap(m, 4096);

    unlink(path);
}

int main(int argc, char **argv)
{
    (void)argc;
    random_tests();
    proc_tests(argv[0]);
    protect_tests();
    file_tests();
    printf("%d failure(s)\n", failures);
    return failures != 0;
}
