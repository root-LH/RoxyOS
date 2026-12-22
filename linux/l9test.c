#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <unistd.h>
#include "arch.h"

/*
 * 64-5: demand paging, copy-on-write fork, MAP_SHARED over the page cache,
 * SIGBUS past the end of a file, NX, ftruncate, msync, madvise, and files
 * deleted or replaced while they are in use.
 */

#define PAGE 4096
#define MB   (1024 * 1024)
#define RW   (PROT_READ | PROT_WRITE)
#define ANON (MAP_PRIVATE | MAP_ANONYMOUS)
/* <linux/futex.h> is not in the musl sysroot. */
#define FUTEX_WAIT 0
#define FUTEX_WAKE 1

#define FILE_NAME "/tmp/l9file"

static int failures;

static void check(const char *what, int ok)
{
    printf("%-56s %s\n", what, ok ? "ok" : "FAIL");
    fflush(stdout);
    failures += !ok;
}

static int child_status(pid_t pid)
{
    int status = -1;

    waitpid(pid, &status, 0);

    return status;
}

/* ---- Faults ---- */

static sigjmp_buf jump;
static volatile int got_code;
static void *volatile got_addr;

static void on_fault(int sig, siginfo_t *info, void *uc)
{
    (void)uc;
    got_code = info->si_code;
    got_addr = info->si_addr;
    siglongjmp(jump, sig);
}

static void catch_faults(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, 0);
    sigaction(SIGBUS, &sa, 0);
}

enum { READ, WRITE, CALL };

/* The signal that an access at p raises (0 = none). */
static int fault_of(void *p, int how)
{
    int sig = sigsetjmp(jump, 1);

    if (sig)
        return sig;

    if (how == READ)
        (void)*(volatile char *)p;
    else if (how == WRITE)
        *(volatile char *)p = 1;
    else
        ((void (*)(void))(uintptr_t)p)();

    return 0;
}

static int all_bytes(const char *p, int value, size_t len)
{
    for (size_t i = 0; i < len; i++)
        if (p[i] != (char)value)
            return 0;

    return 1;
}

static long free_pages(void)
{
    struct sysinfo si;

    sysinfo(&si);

    return (long)((unsigned long long)si.freeram * si.mem_unit / PAGE);
}

/* The permissions of the mapping that starts at addr in /proc/self/maps. */
static int maps_has(const void *addr, const char *perms)
{
    static char buf[16384];
    char want[64];
    int fd = open("/proc/self/maps", O_RDONLY), len = 0, n;

    while ((n = (int)read(fd, buf + len, sizeof(buf) - 1 - (size_t)len)) > 0)
        len += n;

    close(fd);
    buf[len] = 0;
    snprintf(want, sizeof(want), "%08lx-", (unsigned long)addr);

    char *line = strstr(buf, want);

    return line && (line = strchr(line, ' ')) && !strncmp(line + 1, perms, 4);
}

/* ---- Tests ---- */

static void demand_paging(void)
{
    long before = free_pages();
    char *p = mmap(0, 32 * MB, RW, ANON, -1, 0);

    check("mmap 32 MB", p != MAP_FAILED);
    check("  takes no memory yet", before - free_pages() < 1024);

    p[0] = 1;
    p[16 * MB] = 2;
    check("  zeros, and what was written", p[0] == 1 && p[16 * MB] == 2 && p[1] == 0 && p[32 * MB - 1] == 0);
    check("  only touched pages take memory", before - free_pages() < 1024);

    check("madvise(MADV_DONTNEED)", madvise(p, 32 * MB, MADV_DONTNEED) == 0 && p[0] == 0 && p[16 * MB] == 0);
    munmap(p, 32 * MB);
    errno = 0;
    check("  over a hole: ENOMEM", madvise(p, PAGE, MADV_DONTNEED) == -1 && errno == ENOMEM);

    /* The kernel brings pages in too. */
    int fds[2];

    p = mmap(0, 4 * PAGE, RW, ANON, -1, 0);
    check("write() from untouched memory", pipe(fds) == 0 && write(fds[1], p + 50, PAGE) == PAGE);
    check("read() into untouched memory", read(fds[0], p + PAGE + 100, PAGE) == PAGE && all_bytes(p, 0, 4 * PAGE));
    close(fds[0]);
    close(fds[1]);

    p = mmap(p, 4 * PAGE, PROT_NONE, ANON | MAP_FIXED, -1, 0);
    errno = 0;
    check("MAP_FIXED_NOREPLACE on a mapping: EEXIST",
          mmap(p, PAGE, RW, ANON | MAP_FIXED_NOREPLACE, -1, 0) == MAP_FAILED && errno == EEXIST);
    munmap(p, 4 * PAGE);
    check("  on free memory", mmap(p, PAGE, RW, ANON | MAP_FIXED_NOREPLACE, -1, 0) == p);
    munmap(p, PAGE);
    check("mmap 1 TB or 3 GB fails",
          mmap(0, sizeof(long) == 8 ? (size_t)1 << 40 : (size_t)3 << 30, RW, ANON, -1, 0) == MAP_FAILED);
}

static void cow_fork(void)
{
    enum { SIZE = 24 * MB };
    char *p = mmap(0, SIZE, RW, ANON, -1, 0);
    int to_child[2], to_parent[2];
    char c;

    for (int i = 0; i < SIZE; i += PAGE)
        p[i] = (char)(i / PAGE);

    if (pipe(to_child) || pipe(to_parent))
        return;

    long before = free_pages();
    pid_t pid = fork();

    if (pid == 0)
    {
        int ok = 1;

        for (int i = 0; i < SIZE; i += PAGE)
            ok &= p[i] == (char)(i / PAGE);

        p[0] = 77;
        p[PAGE] = 78;
        ok &= write(to_parent[1], &c, 1) == 1 && read(to_child[0], &c, 1) == 1;
        ok &= p[0] == 77 && p[2 * PAGE] == 2 && p[3 * PAGE] == 3;   /* not what the parent wrote */
        _exit(ok ? 0 : 1);
    }

    (void)!read(to_parent[0], &c, 1);
    check("fork of 24 MB shares the pages", before - free_pages() < 2048);
    check("  the child's writes stay there", p[0] == 0 && p[PAGE] == 1);
    p[2 * PAGE] = 99;

    /* The kernel's own writes must break the sharing too. */
    (void)!write(to_parent[1], "x", 1);
    (void)!read(to_parent[0], p + 3 * PAGE, 1);
    (void)!write(to_child[1], &c, 1);
    check("  and the parent's here", child_status(pid) == 0 && p[2 * PAGE] == 99 && p[3 * PAGE] == 'x');

    /* Four at a time would not fit in 128 MB if they were copied. */
    pid_t kids[4];
    int ok = 1;

    for (int i = 0; i < 4; i++)
        if ((kids[i] = fork()) == 0)
        {
            (void)!read(to_child[0], &c, 1);
            _exit(p[5 * PAGE] == 5 ? 0 : 1);
        }

    (void)!write(to_child[1], "abcd", 4);

    for (int i = 0; i < 4; i++)
        ok &= kids[i] > 0 && child_status(kids[i]) == 0;

    check("  four children at once", ok);

    /* Grandchildren, each writing the same page. */
    pid = fork();

    if (pid == 0)
    {
        p[0] = 1;

        pid_t g = fork();

        if (g == 0)
        {
            p[0]++;
            _exit(p[0] == 2 ? 0 : 1);
        }

        int s = child_status(g);

        p[0] += 10;
        _exit(s == 0 && p[0] == 11 ? 0 : 1);
    }

    check("  a grandchild", child_status(pid) == 0 && p[0] == 0);
    munmap(p, SIZE);

    for (int i = 0; i < 2; i++)
    {
        close(to_child[i]);
        close(to_parent[i]);
    }
}

static void shared_anonymous(void)
{
    volatile int *p = mmap(0, 2 * PAGE, RW, MAP_SHARED | MAP_ANONYMOUS, -1, 0);

    check("MAP_SHARED | MAP_ANONYMOUS", p != MAP_FAILED && p[0] == 0);
    p[1] = 5;

    pid_t pid = fork();

    if (pid == 0)
    {
        p[1]++;
        p[1024] = 7;        /* a page the parent has not touched */

        /* Woken by the parent through the same memory. */
        while (p[0] == 0)
            syscall(SYS_futex, p, FUTEX_WAIT, 0, 0, 0, 0);

        _exit(p[0] == 1 ? 0 : 1);
    }

    usleep(50000);
    p[0] = 1;

    int woken = (int)syscall(SYS_futex, p, FUTEX_WAKE, 1, 0, 0, 0);

    check("  a futex between two processes", woken == 1 && child_status(pid) == 0);
    check("  the child's writes are seen", p[1] == 6 && p[1024] == 7);
    munmap((void *)p, 2 * PAGE);
}

static int make_file(const char *path, int size)
{
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    char buf[512];

    for (int i = 0; i < size; i += (int)sizeof(buf))
    {
        int n = size - i < (int)sizeof(buf) ? size - i : (int)sizeof(buf);

        memset(buf, 'a' + i / PAGE, sizeof(buf));

        if (write(fd, buf, (size_t)n) != n)
            return -1;
    }

    return fd;
}

static void shared_file(void)
{
    int fd = make_file(FILE_NAME, 3 * PAGE + 100);
    char buf[64];
    char *s = mmap(0, 4 * PAGE, RW, MAP_SHARED, fd, 0);
    char *t = mmap(0, PAGE, PROT_READ, MAP_SHARED, fd, PAGE);
    char *v = mmap(0, 4 * PAGE, RW, MAP_PRIVATE, fd, 0);

    check("MAP_SHARED of a file", s != MAP_FAILED && t != MAP_FAILED && v != MAP_FAILED &&
          s[0] == 'a' && s[3 * PAGE] == 'd');
    check("  zeros after the end, in the last page", all_bytes(s + 3 * PAGE + 100, 0, PAGE - 100));

    memcpy(s + PAGE + 10, "through the mapping", 19);
    check("  read() sees a store", pread(fd, buf, 19, PAGE + 10) == 19 && !memcmp(buf, "through the mapping", 19));
    check("  so does another mapping", !memcmp(t + 10, "through the mapping", 19));

    check("  the mapping sees a write()", pwrite(fd, "WRITE", 5, 2 * PAGE + 7) == 5 && !memcmp(s + 2 * PAGE + 7, "WRITE", 5));

    v[0] = 'P';
    check("  MAP_PRIVATE keeps its store", s[0] == 'a' && pread(fd, buf, 1, 0) == 1 && buf[0] == 'a');
    s[1] = 'S';
    check("  and no longer sees that page change", v[0] == 'P' && v[1] == 'a');

    pid_t pid = fork();

    if (pid == 0)
    {
        s[20] = 'C';
        v[20] = 'C';
        _exit(0);
    }

    check("  shared with a child", child_status(pid) == 0 && s[20] == 'C' && v[20] == 'a');
    check("  msync", msync(s, 4 * PAGE, MS_SYNC) == 0 && msync(s, 4 * PAGE, MS_ASYNC) == 0);
    s[21] = 'L';        /* dirty again after msync */
    check("  fsync, fdatasync", fsync(fd) == 0 && fdatasync(fd) == 0);

    munmap(s, 4 * PAGE);
    munmap(t, PAGE);
    munmap(v, 4 * PAGE);
    errno = 0;
    check("  msync of nothing: ENOMEM", msync(s, PAGE, MS_SYNC) == -1 && errno == ENOMEM);
    close(fd);

    fd = open(FILE_NAME, O_RDONLY);
    check("  all of it in the file afterwards", pread(fd, buf, 22, 0) == 22 && buf[1] == 'S' && buf[20] == 'C' && buf[21] == 'L');

    s = mmap(0, PAGE, PROT_READ, MAP_SHARED, fd, 0);
    errno = 0;
    check("  read-only descriptor: no PROT_WRITE later",
          s != MAP_FAILED && mprotect(s, PAGE, RW) == -1 && errno == EACCES && fault_of(s, WRITE) == SIGSEGV);
    munmap(s, PAGE);
    close(fd);
}

static void sizes(void)
{
    int fd = make_file(FILE_NAME, 2 * PAGE + 50);
    char buf[200];
    struct stat st;
    char *s = mmap(0, 4 * PAGE, RW, MAP_SHARED, fd, 0);

    check("SIGBUS past the end of the file", fault_of(s + 3 * PAGE, READ) == SIGBUS && got_code == BUS_ADRERR &&
          got_addr == s + 3 * PAGE);
    errno = 0;
    check("  EFAULT for a system call", write(fd, s + 3 * PAGE, 1) == -1 && errno == EFAULT);

    check("ftruncate, longer", ftruncate(fd, 3 * PAGE + 10) == 0 && fstat(fd, &st) == 0 && st.st_size == 3 * PAGE + 10);
    check("  the new part is zero", pread(fd, buf, 100, 2 * PAGE + 50) == 100 && all_bytes(buf, 0, 100) && s[3 * PAGE] == 0);

    s[3 * PAGE] = 'y';
    check("ftruncate, shorter", ftruncate(fd, PAGE + 5) == 0 && fstat(fd, &st) == 0 && st.st_size == PAGE + 5);
    check("  the mapping ends there", fault_of(s + 2 * PAGE, READ) == SIGBUS && fault_of(s + 3 * PAGE, WRITE) == SIGBUS);
    check("  and what is left stays", s[0] == 'a' && s[PAGE + 4] == 'b' && s[PAGE + 5] == 0);
    check("  longer again: zeros", ftruncate(fd, 3 * PAGE) == 0 && s[PAGE + 5] == 0 && s[2 * PAGE] == 0 && s[3 * PAGE - 1] == 0 &&
          pread(fd, buf, 100, PAGE + 3) == 100 && buf[1] == 'b' && all_bytes(buf + 2, 0, 98));

    check("truncate by path", truncate(FILE_NAME, 3) == 0 && stat(FILE_NAME, &st) == 0 && st.st_size == 3);
    munmap(s, 4 * PAGE);
    close(fd);

    fd = open(FILE_NAME, O_RDONLY);
    errno = 0;
    check("  read-only descriptor: EINVAL", ftruncate(fd, 0) == -1 && errno == EINVAL);
    close(fd);

    /* Through the indirect blocks and back: nothing may be left behind or lost. */
    fd = make_file(FILE_NAME, 40 * PAGE);
    check("ftruncate in the middle of a larger file", ftruncate(fd, 17 * PAGE + 700) == 0 && ftruncate(fd, 40 * PAGE) == 0 &&
          pread(fd, buf, 200, 17 * PAGE + 600) == 200 && all_bytes(buf, 'a' + 17, 100) && all_bytes(buf + 100, 0, 100) &&
          pread(fd, buf, 200, 30 * PAGE) == 200 && all_bytes(buf, 0, 200));
    close(fd);
}

static void deleted_files(void)
{
    int fd = make_file(FILE_NAME, 2 * PAGE);
    char c = 0;
    struct stat st;
    char *s = mmap(0, 2 * PAGE, RW, MAP_SHARED, fd, 0);

    check("unlink of an open, mapped file", unlink(FILE_NAME) == 0 && access(FILE_NAME, F_OK) == -1);
    check("  it still works", s[PAGE] == 'b' && (s[0] = 'z') && pread(fd, &c, 1, 0) == 1 && c == 'z' &&
          fstat(fd, &st) == 0 && st.st_nlink == 0);

    int fd2 = make_file(FILE_NAME, PAGE);

    check("  a new file of that name is another one", fd2 >= 0 && pread(fd2, &c, 1, 0) == 1 && c == 'a' && s[0] == 'z');
    close(fd);
    check("  the mapping outlives the descriptor", s[PAGE + 1] == 'b');
    munmap(s, 2 * PAGE);

    int fd3 = make_file("/tmp/l9new", 10);

    check("rename over an open file", rename("/tmp/l9new", FILE_NAME) == 0 && fstat(fd2, &st) == 0 && st.st_size == PAGE &&
          stat(FILE_NAME, &st) == 0 && st.st_size == 10);
    close(fd2);
    close(fd3);
    unlink(FILE_NAME);
}

static void programs(const char *self)
{
    errno = 0;
    check("open a running program for writing: ETXTBSY", open(self, O_WRONLY) == -1 && errno == ETXTBSY);

    /* A copy, deleted while it runs. */
    int in = open(self, O_RDONLY), out = open("/tmp/l9prog", O_WRONLY | O_CREAT | O_TRUNC, 0755);
    char buf[4096];
    int n;

    while ((n = (int)read(in, buf, sizeof(buf))) > 0)
        if (write(out, buf, (size_t)n) != n)
            break;

    close(in);
    close(out);

    pid_t pid = fork();

    if (pid == 0)
    {
        execl("/tmp/l9prog", "l9prog", "--unlink-self", (char *)0);
        _exit(9);
    }

    check("a program deletes itself and goes on", child_status(pid) == 0 && access("/tmp/l9prog", F_OK) == -1);
}

static void protection(int has_nx)
{
    /* mov $42, %eax; ret */
    static const unsigned char code[] = { 0xB8, 42, 0, 0, 0, 0xC3 };
    char *p = mmap(0, 3 * PAGE, RW, ANON, -1, 0);

    memcpy(p + PAGE, code, sizeof(code));

    if (has_nx)
    {
        check("NX: calling data faults", fault_of(p + PAGE, CALL) == SIGSEGV && got_code == SEGV_ACCERR && got_addr == p + PAGE);

        char on_stack[16];

        memcpy(on_stack, code, sizeof(code));
        check("  so does the stack", fault_of(on_stack, CALL) == SIGSEGV && got_code == SEGV_ACCERR);

        char *heap = malloc(16);

        memcpy(heap, code, sizeof(code));
        check("  and the heap", fault_of(heap, CALL) == SIGSEGV);
        free(heap);
    }

    check("PROT_EXEC: it runs", mprotect(p + PAGE, PAGE, PROT_READ | PROT_EXEC) == 0 &&
          ((int (*)(void))(uintptr_t)(p + PAGE))() == 42);
    check("  and is read-only", fault_of(p + PAGE, WRITE) == SIGSEGV && got_code == SEGV_ACCERR);
    check("maps: rw-p, r-xp, rw-p", maps_has(p + PAGE, "r-xp") && maps_has(p + 2 * PAGE, "rw-p"));

    if (has_nx)
        check("  taken away again", mprotect(p + PAGE, PAGE, PROT_READ) == 0 && fault_of(p + PAGE, CALL) == SIGSEGV);

    munmap(p + PAGE, PAGE);
    check("a hole: SEGV_MAPERR", fault_of(p + PAGE, READ) == SIGSEGV && got_code == SEGV_MAPERR);
    check("  its neighbours stay", fault_of(p, WRITE) == 0 && fault_of(p + 2 * PAGE, WRITE) == 0);
    munmap(p, 3 * PAGE);
    check("writing a constant faults", fault_of((void *)(uintptr_t)code, WRITE) == SIGSEGV && got_code == SEGV_ACCERR);
}

/* The page cache gives its memory back; a mapping keeps its pages meanwhile. */
static void pressure(void)
{
    int fd = make_file(FILE_NAME, 20 * PAGE);
    char *s = mmap(0, 20 * PAGE, RW, MAP_SHARED, fd, 0);
    long pages = free_pages();

    s[5 * PAGE] = '!';

    if (pages > 40000)
        pages = 40000;      /* a large machine: no need to fill it */

    char *p = mmap(0, (size_t)pages * PAGE, RW, ANON | MAP_NORESERVE, -1, 0);
    pid_t pid = p == MAP_FAILED ? -1 : fork();

    if (pid == 0)
    {
        for (long i = 0; i < pages - 200; i++)
            p[i * PAGE] = (char)i;

        for (long i = 0; i < pages - 200; i++)
            if (p[i * PAGE] != (char)i)
                _exit(1);

        _exit(0);
    }

    check("nearly all memory in use", pid > 0 && child_status(pid) == 0);
    check("  mapped file pages are intact", s[5 * PAGE] == '!' && s[6 * PAGE] == 'a' + 6 && s[19 * PAGE] == 'a' + 19);
    munmap(p, (size_t)pages * PAGE);
    munmap(s, 20 * PAGE);
    close(fd);
    unlink(FILE_NAME);
}

int main(int argc, char **argv)
{
    int on_stack;

    if (argc > 1 && !strcmp(argv[1], "--unlink-self"))
        return unlink("/tmp/l9prog") == 0 && access("/tmp/l9prog", F_OK) == -1 && printf("%s", "") == 0 ? 0 : 1;

    catch_faults();
    demand_paging();
    cow_fork();
    shared_anonymous();
    shared_file();
    sizes();
    deleted_files();
    programs(access("/proc/self/exe", F_OK) == 0 ? "/proc/self/exe" : argv[0]);

    /* The i386 kernel's page tables have no NX bit; there user space ends at 3 GB. */
    protection((uintptr_t)&on_stack > 0xC0000000u);
    pressure();

    printf("%d failure(s)\n", failures);

    return failures != 0;
}
