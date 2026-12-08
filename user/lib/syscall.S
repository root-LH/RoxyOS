/*
 * int 0x80 wrappers (cdecl). eax = syscall number (kernel/include/uapi/abi.h),
 * ebx/ecx/edx = arguments, result in eax. ebx is callee-saved in the i386
 * ABI, so it is saved around the trap (the arguments are then at 8(%esp)).
 * Every wrapper loads all three argument registers; the kernel ignores the
 * ones a call does not take.
 *
 * The kernel reports failure as -errno (-4095..-1). SYSCALL turns that into
 * the C convention: errno = code, return -1. SYSCALL_RAW passes eax through
 * for calls that cannot fail and whose result may look negative (times).
 *
 * GNU as syntax, run through the C preprocessor: gcc builds it on the host
 * and tcc inside RoxyOS (the self-hosted libc, /usr/src/libc).
 */

#define TRAP(nr) \
    push %ebx; \
    mov $(nr), %eax; \
    mov 8(%esp), %ebx; \
    mov 12(%esp), %ecx; \
    mov 16(%esp), %edx; \
    int $0x80; \
    pop %ebx

#define SYSCALL(name, nr) \
    .globl name; \
    .type name, @function; \
name: \
    TRAP(nr); \
    cmp $-4095, %eax; \
    jae __syscall_error; \
    ret

#define SYSCALL_RAW(name, nr) \
    .globl name; \
    .type name, @function; \
name: \
    TRAP(nr); \
    ret

    .text

/* eax = -errno: errno = code, return -1 */
__syscall_error:
    neg %eax
    mov %eax, errno
    mov $-1, %eax
    ret

SYSCALL(write,       0)     /* fd, buf, len */
SYSCALL(getkey,      1)     /* raw key, no echo */
SYSCALL(open,        2)     /* path, flags */
SYSCALL(read,        3)     /* fd, buf, len */
SYSCALL(close,       4)     /* fd */
SYSCALL_RAW(_exit,   5)     /* code (does not return) */
SYSCALL(sys_sleep,   6)     /* ticks */
SYSCALL(fork,        7)
SYSCALL(execve,      8)     /* path, argv, envp */
SYSCALL(waitpid,     9)     /* pid, &status, options */
SYSCALL_RAW(getpid, 10)
SYSCALL(sbrk,       11)     /* increment */
SYSCALL(lseek,      12)     /* fd, offset, whence */
SYSCALL(stat,       13)     /* path, &st */
SYSCALL(kill,       14)     /* pid, sig */
SYSCALL_RAW(yield,  15)
SYSCALL_RAW(uptime_ms, 16)
SYSCALL(mkdir,      17)     /* path */
SYSCALL(unlink,     18)     /* path */
SYSCALL(rmdir,      19)     /* path */
SYSCALL(rename,     20)     /* old, new */
SYSCALL(chdir,      21)     /* path */
SYSCALL(sys_getcwd, 22)     /* buf, size -> length */
SYSCALL(getdirent,  23)     /* fd, &dirent -> 1 / 0 at the end */
SYSCALL(dup,        24)     /* fd */
SYSCALL(dup2,       25)     /* fd, newfd */
SYSCALL(pipe,       26)     /* int fds[2] */
SYSCALL(fstat,      27)     /* fd, &st */
SYSCALL_RAW(sys_clock, 28)  /* -> seconds since 1970 */
SYSCALL(setpgid,    29)     /* pid, pgid (0 = self / own pid) */
SYSCALL(getpgid,    30)     /* pid (0 = self) */
SYSCALL(tcsetpgrp,  31)     /* pgid that gets Ctrl+C (0 = none) */
SYSCALL_RAW(tcgetpgrp, 32)
SYSCALL(procinfo,   33)     /* slot, &info -> 1 / 0 free / -1 past the end */
SYSCALL(meminfo,    34)     /* &info */
SYSCALL(statfs,     35)     /* path, &info */
SYSCALL(pciinfo,    36)     /* index, &info */
SYSCALL(reboot,     37)     /* REBOOT_RESTART / REBOOT_POWEROFF */
SYSCALL(sys_isatty, 38)     /* fd -> 1, or -1 (ENOTTY, EBADF) */
SYSCALL(netinfo,    39)     /* index, &info */
SYSCALL(arpinfo,    40)     /* slot, &info -> 1 / 0 free / -1 past the end */
SYSCALL(netconfig,  41)     /* ifname, &config */
SYSCALL(socketcall, 42)     /* SOCKOP_*, args[] (lib/socket.c) */
SYSCALL(sockinfo,   43)     /* index, &info -> 0 / -1 past the end */
SYSCALL(poll,       44)     /* fds, nfds, timeout_ms -> ready count */
SYSCALL(fcntl,      45)     /* fd, F_*, arg */
