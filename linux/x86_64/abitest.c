/*
 * ROADMAP 64-3: what only an x86-64 program can see of the kernel.
 *
 *   syscall    every register but rax, rcx, r11 survives a call
 *   signals    all registers and the red zone survive a handler, wherever
 *              it interrupts; a bad frame or handler is a SIGSEGV
 *   bases      arch_prctl FS/GS, kept across context switches and fork
 *   addresses  64-bit pointers, results and offsets; bad ones are errors
 *   both ABIs  exec from one to the other and back, int 0x80 in 64-bit code
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include "../arch.h"

#define ARCH_SET_GS 0x1001
#define ARCH_SET_FS 0x1002
#define ARCH_GET_FS 0x1003
#define ARCH_GET_GS 0x1004

static int failures;

static void check(const char *what, int ok)
{
    printf("%-56s %s\n", what, ok ? "ok" : "FAIL");
    fflush(stdout);
    failures += !ok;
}

/* Runs fn in a child; returns its wait status. */
static int in_child(void (*fn)(void))
{
    int status = -1;
    pid_t pid = fork();

    if (pid == 0)
    {
        fn();
        _exit(0);
    }

    waitpid(pid, &status, 0);
    return status;
}

static int segv(int status)
{
    return WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV;
}

/* ---- registers ---- */

/*
 * Fills the registers and the red zone with known values, runs a stretch
 * of code (a system call, or a loop of `spins` turns for a timer signal
 * to land in) and returns how many of them changed.
 */
long reg_probe(long nr, long spins);

__asm__(
    ".text\n"
    ".globl reg_probe\n"
    "reg_probe:\n"
    "    push %rbx; push %rbp; push %r12; push %r13; push %r14; push %r15\n"
    "    mov %rdi, %rax\n"
    "    mov %rsi, %rcx\n"
    "    movabs $0x1111222233334444, %rbx\n"
    "    movabs $0x2111222233334444, %rbp\n"
    "    movabs $0x3111222233334444, %rdi\n"
    "    movabs $0x4111222233334444, %rsi\n"
    "    movabs $0x5111222233334444, %rdx\n"
    "    movabs $0x6111222233334444, %r8\n"
    "    movabs $0x7111222233334444, %r9\n"
    "    movabs $0x8111222233334444, %r10\n"
    "    movabs $0x9111222233334444, %r12\n"
    "    movabs $0xa111222233334444, %r13\n"
    "    movabs $0xb111222233334444, %r14\n"
    "    movabs $0xc111222233334444, %r15\n"
    "    mov %rbx, -8(%rsp)\n"
    "    mov %r15, -128(%rsp)\n"
    "    test %rcx, %rcx\n"
    "    jnz 1f\n"
    "    syscall\n"
    "    jmp 2f\n"
    "1:  movabs $0xd111222233334444, %r11\n"
    "3:  dec %rcx\n"
    "    jnz 3b\n"
    "    movabs $0xd111222233334444, %rax\n"
    "    cmp %rax, %r11\n"
    "    mov $0, %eax\n"
    "    setne %al\n"
    "    jmp 4f\n"
    "2:  xor %eax, %eax\n"
    "4:  xor %ecx, %ecx\n"
    ".macro same reg, value\n"
    "    movabs $\\value, %r11\n"
    "    cmp %r11, \\reg\n"
    "    setne %cl\n"
    "    add %rcx, %rax\n"
    ".endm\n"
    "    same %rbx, 0x1111222233334444\n"
    "    same %rbp, 0x2111222233334444\n"
    "    same %rdi, 0x3111222233334444\n"
    "    same %rsi, 0x4111222233334444\n"
    "    same %rdx, 0x5111222233334444\n"
    "    same %r8, 0x6111222233334444\n"
    "    same %r9, 0x7111222233334444\n"
    "    same %r10, 0x8111222233334444\n"
    "    same %r12, 0x9111222233334444\n"
    "    same %r13, 0xa111222233334444\n"
    "    same %r14, 0xb111222233334444\n"
    "    same %r15, 0xc111222233334444\n"
    "    same -8(%rsp), 0x1111222233334444\n"
    "    same -128(%rsp), 0xc111222233334444\n"
    "    pop %r15; pop %r14; pop %r13; pop %r12; pop %rbp; pop %rbx\n"
    "    ret\n");

static volatile int ticks, ticks_aligned = 1;

static void on_tick(int sig)
{
    double d[2] __attribute__((aligned(16)));

    (void)sig;
    ticks_aligned &= ((uintptr_t)d & 15) == 0;
    ticks++;

    /* Overwrite everything a call may overwrite, and some stack. */
    volatile char mess[512];

    memset((void *)mess, 0xEE, sizeof(mess));
    __asm__ volatile("mov $-1, %%rcx; mov %%rcx, %%r8; mov %%rcx, %%r9; mov %%rcx, %%r10; mov %%rcx, %%r11;"
                     "mov %%rcx, %%rdx; mov %%rcx, %%rsi; mov %%rcx, %%rdi; pxor %%xmm0, %%xmm0"
                     : : : "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", "xmm0");
}

static void registers(void)
{
    check("syscall keeps every register but rax, rcx, r11", reg_probe(SYS_getppid, 0) == 0);
    check("... when it switches to another process", reg_probe(SYS_sched_yield, 0) == 0);

    struct itimerval it = { { 0, 2000 }, { 0, 2000 } };
    long changed = 0;

    signal(SIGALRM, on_tick);
    setitimer(ITIMER_REAL, &it, NULL);

    for (int i = 0; i < 1000 && ticks < 30; i++)
        changed += reg_probe(0, 2000000);

    memset(&it, 0, sizeof(it));
    setitimer(ITIMER_REAL, &it, NULL);
    signal(SIGALRM, SIG_DFL);
    check("handlers interrupted the loop", ticks >= 30);
    check("... all registers and the red zone survived them", changed == 0);
    check("... their stack was 16-byte aligned", ticks_aligned);
}

/* ---- signal frames ---- */

static volatile int info_ok;

static void on_info(int sig, siginfo_t *si, void *ucv)
{
    ucontext_t *uc = ucv;

    info_ok = sig == SIGUSR1 && si->si_signo == SIGUSR1 && si->si_code == SI_QUEUE &&
              si->si_pid == getpid() && si->si_value.sival_ptr == (void *)0x123456789abcdefL &&
              uc->uc_mcontext.gregs[REG_RSP] > (greg_t)(uintptr_t)&uc &&
              (uc->uc_mcontext.gregs[REG_CSGSFS] & 0xFFFF) == 0x2B;
}

static void on_fault_skip(int sig, siginfo_t *si, void *ucv)
{
    ucontext_t *uc = ucv;

    (void)sig;
    info_ok = si->si_addr == (void *)0x7000deadb000L && uc->uc_mcontext.gregs[REG_CR2] == 0x7000deadb000L;
    uc->uc_mcontext.gregs[REG_RAX] = 0x1234567890L;
    uc->uc_mcontext.gregs[REG_RIP] += 3;        /* mov (%rax), %rax */
}

static void on_bad_rip(int sig, siginfo_t *si, void *uc)
{
    (void)sig;
    (void)si;
    ((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP] = (greg_t)0x8000000000000000UL;
}

static void set_action(int sig, void (*fn)(int, siginfo_t *, void *))
{
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = fn;
    sa.sa_flags = SA_SIGINFO;
    sigaction(sig, &sa, NULL);
}

static void bad_rip(void)
{
    set_action(SIGUSR1, on_bad_rip);
    raise(SIGUSR1);
}

static void bad_handler(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = (void (*)(int))0x8000000000000000UL;
    sigaction(SIGUSR1, &sa, NULL);
    raise(SIGUSR1);
}

static void bad_frame(void)
{
    __asm__ volatile("mov $0x4000000000000000, %%rsp; mov $15, %%eax; syscall" : : : "rax", "memory");
}

static void frames(void)
{
    set_action(SIGUSR1, on_info);
    sigqueue(getpid(), SIGUSR1, (union sigval){ .sival_ptr = (void *)0x123456789abcdefL });
    check("siginfo with a 64-bit value, ucontext", info_ok);
    signal(SIGUSR1, SIG_DFL);

    unsigned long v;

    info_ok = 0;
    set_action(SIGSEGV, on_fault_skip);
    __asm__ volatile(".byte 0x48, 0x8b, 0x00" : "=a"(v) : "a"(0x7000deadb000L));
    signal(SIGSEGV, SIG_DFL);
    check("fault address; the handler changed rax and rip", info_ok && v == 0x1234567890UL);

    check("sigreturn to a non-canonical rip -> SIGSEGV", segv(in_child(bad_rip)));
    check("a non-canonical handler -> SIGSEGV", segv(in_child(bad_handler)));
    check("sigreturn with rsp nowhere -> SIGSEGV", segv(in_child(bad_frame)));
}

/* ---- FS and GS bases ---- */

static long prctl_(int code, unsigned long addr)
{
    return syscall(SYS_arch_prctl, code, addr);
}

static unsigned long gs_word(void)
{
    unsigned long v;

    __asm__ volatile("mov %%gs:0, %0" : "=r"(v));
    return v;
}

static void bases(void)
{
    static unsigned long slot[2] = { 0xAAAA, 0xBBBB };
    unsigned long fs = 0, gs = 1, self;

    __asm__ volatile("mov %%fs:0, %0" : "=r"(self));
    check("ARCH_GET_FS is the thread pointer", prctl_(ARCH_GET_FS, (unsigned long)&fs) == 0 && fs == self);
    check("ARCH_GET_GS: 0 at first", prctl_(ARCH_GET_GS, (unsigned long)&gs) == 0 && gs == 0);
    check("ARCH_SET_GS", prctl_(ARCH_SET_GS, (unsigned long)&slot[0]) == 0 && gs_word() == 0xAAAA);
    errno = 0;
    check("... non-canonical -> EPERM", prctl_(ARCH_SET_GS, 0x8000000000000000UL) == -1 && errno == EPERM);
    errno = 0;
    check("... a kernel address -> EPERM", prctl_(ARCH_SET_FS, 0xFFFFFFFF80000000UL) == -1 && errno == EPERM);
    errno = 0;
    check("unknown code -> EINVAL", prctl_(0x9999, 0) == -1 && errno == EINVAL);

    /* Two processes with different GS bases, taking turns. */
    pid_t pid = fork();
    int bad = 0, status = 0;

    if (pid == 0)
    {
        bad = gs_word() != 0xAAAA;              /* fork keeps it */
        prctl_(ARCH_SET_GS, (unsigned long)&slot[1]);

        for (int i = 0; i < 2000; i++)
        {
            sched_yield();
            bad |= gs_word() != 0xBBBB;
        }

        _exit(bad);
    }

    for (int i = 0; i < 2000; i++)
    {
        sched_yield();
        bad |= gs_word() != 0xAAAA;
    }

    waitpid(pid, &status, 0);
    check("each process keeps its own across switches", !bad && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/* ---- addresses, results, offsets ---- */

static void wild_jump(void)
{
    ((void (*)(void))0x8000000000000000UL)();
}

static void addresses(void)
{
    unsigned char *m = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int local;

    check("mmap gives addresses above 4 GB", m != MAP_FAILED && (uintptr_t)m > 0xFFFFFFFFUL);
    check("the stack is at the top of the lower half", (uintptr_t)&local > 0x7FFFFF000000UL);

    unsigned char *at = mmap((void *)0x123456789000L, 4096, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);

    check("MAP_FIXED anywhere in it", at == (void *)0x123456789000L && (at[0] = 1) == 1);
    munmap(at, 4096);

    /* The last page of the lower half is left out: no syscall can return past it. */
    check("MAP_FIXED on the last page -> error", mmap((void *)0x7FFFFFFFF000L, 4096, PROT_READ,
          MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED);
    check("MAP_FIXED in the kernel half -> error", mmap((void *)0xFFFF800000000000UL, 4096, PROT_READ,
          MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED);

    int fd = open("/proc/self/exe", O_RDONLY);

    errno = 0;
    check("read into the kernel half -> EFAULT", syscall(SYS_read, fd, 0xFFFFFFFF80100000UL, 16) == -1 &&
          errno == EFAULT);
    errno = 0;
    check("read into a non-canonical address -> EFAULT", syscall(SYS_read, fd, 0x8000000000000000UL, 16) == -1 &&
          errno == EFAULT);
    errno = 0;
    check("write from a wrapping range -> EFAULT", syscall(SYS_write, 1, ~0UL - 4, 4096) == -1 && errno == EFAULT);
    errno = 0;
    check("lseek past 4 GB is refused, not cut", lseek(fd, 0x100000001L, SEEK_SET) == -1 && errno == EINVAL);
    errno = 0;
    check("pread past 4 GB is refused, not cut", pread(fd, m, 4, 0x100000001L) == -1 && errno == EFBIG);
    errno = 0;
    check("mmap with an unaligned offset -> EINVAL", syscall(SYS_mmap, 0, 4096, PROT_READ, MAP_PRIVATE, fd, 100) == -1 &&
          errno == EINVAL);

    struct iovec iov[2] = { { m, 4 }, { m + 4096, 4 } };

    lseek(fd, 0, SEEK_SET);
    check("readv above 4 GB", readv(fd, iov, 2) == 8 && memcmp(m, "\177ELF", 4) == 0 && m[4096] == 2);
    close(fd);

    /* Not sbrk(): musl's only answers sbrk(0). A program with a fixed address has a low heap: 5 GB more is refused. */
    char *heap = (char *)syscall(SYS_brk, 0);

    check("brk grows", (char *)syscall(SYS_brk, heap + 8192) == heap + 8192 && (heap[8191] = 1) == 1);
    check("brk 5 GB away is refused, not cut", (char *)syscall(SYS_brk, heap + 0x140000000L) == heap + 8192);
    check("jump to a non-canonical address -> SIGSEGV", segv(in_child(wild_jump)));
    munmap(m, 8192);

    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct timeval tv = { 1, 500000 }, back = { 0, 0 };
    socklen_t len = sizeof(back);

    check("SO_RCVTIMEO: a 16-byte timeval", setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0 &&
          getsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &back, &len) == 0 && len == sizeof(back) &&
          back.tv_sec == 1 && back.tv_usec == 500000);
    close(s);
}

/* ---- the two ABIs together ---- */

static void run_ia32(void)
{
    execl("/linux/hello", "hello", (char *)NULL);
    _exit(9);
}

/* i386 tlsswitch execs its argument when done: back into a 64-bit program. */
static void there_and_back(void)
{
    execl("/linux/tlsswitch", "tlsswitch", LINUX_DIR "/hello", (char *)NULL);
    _exit(9);
}

static void both(void)
{
    int status = in_child(run_ia32);

    check("exec of an i386 program", WIFEXITED(status) && WEXITSTATUS(status) == 0);
    status = in_child(there_and_back);
    check("... which execs an x86-64 one", WIFEXITED(status) && WEXITSTATUS(status) == 0);

    long r;

    __asm__ volatile("int $0x80" : "=a"(r) : "a"(20) : "r8", "r9", "r10", "r11", "memory");
    check("int 0x80 in 64-bit code: i386 getpid", r == getpid());
}

int main(void)
{
    registers();
    frames();
    bases();
    addresses();
    both();
    printf("%d failure(s)\n", failures);
    return failures != 0;
}
