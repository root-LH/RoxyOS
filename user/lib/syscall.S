/*
 * int 0x80 wrappers (cdecl). eax = syscall number (kernel/include/uapi/sysnum.h:
 * Linux i386 numbers, RoxyOS-only calls from SYS_ROXY_BASE),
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
 * and tcc inside RoxyOS (the self-hosted libc, /usr/src/libc; sysnum.h is
 * installed in /usr/include).
 */

#include "sysnum.h"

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

/* Linux i386 calls */
SYSCALL(write,       SYS_WRITE)      /* fd, buf, len */
SYSCALL(open,        SYS_OPEN)       /* path, flags, mode */
SYSCALL(read,        SYS_READ)       /* fd, buf, len */
SYSCALL(close,       SYS_CLOSE)      /* fd */
SYSCALL_RAW(_exit,   SYS_EXIT)       /* code (does not return) */
SYSCALL(fork,        SYS_FORK)
SYSCALL(execve,      SYS_EXECVE)     /* path, argv, envp */
SYSCALL(waitpid,     SYS_WAITPID)    /* pid, &status, options */
SYSCALL_RAW(getpid,  SYS_GETPID)
SYSCALL_RAW(__brk,   SYS_BRK)        /* addr -> break after the call (lib/malloc.c sbrk) */
SYSCALL(lseek,       SYS_LSEEK)      /* fd, offset, whence */
SYSCALL(stat,        SYS_STAT)       /* path, &st */
SYSCALL(fstat,       SYS_FSTAT)      /* fd, &st */
SYSCALL(kill,        SYS_KILL)       /* pid, sig */
SYSCALL(sched_yield, SYS_SCHED_YIELD)
SYSCALL(mkdir,       SYS_MKDIR)      /* path, mode */
SYSCALL(unlink,      SYS_UNLINK)     /* path */
SYSCALL(rmdir,       SYS_RMDIR)      /* path */
SYSCALL(rename,      SYS_RENAME)     /* old, new */
SYSCALL(chdir,       SYS_CHDIR)      /* path */
SYSCALL(__getcwd,    SYS_GETCWD)     /* buf, size -> length with the NUL */
SYSCALL(getdents64,  SYS_GETDENTS64) /* fd, buf, size -> bytes, 0 at the end */
SYSCALL(dup,         SYS_DUP)        /* fd */
SYSCALL(dup2,        SYS_DUP2)       /* fd, newfd */
SYSCALL(pipe,        SYS_PIPE)       /* int fds[2] */
SYSCALL_RAW(__time,  SYS_TIME)       /* &t or 0 -> seconds since 1970 */
SYSCALL(setpgid,     SYS_SETPGID)    /* pid, pgid (0 = self / own pid) */
SYSCALL(getpgid,     SYS_GETPGID)    /* pid (0 = self) */
SYSCALL(socketcall,  SYS_SOCKETCALL) /* SOCKOP_*, args[] (lib/socket.c) */
SYSCALL(poll,        SYS_POLL)       /* fds, nfds, timeout_ms -> ready count */
SYSCALL(fcntl,       SYS_FCNTL)      /* fd, F_*, arg */
SYSCALL(pause,       SYS_PAUSE)      /* -> -1, errno EINTR after a handler */
SYSCALL_RAW(alarm,   SYS_ALARM)      /* seconds -> seconds left on the old alarm */

/*
 * __syscall4(nr, a, b, c, d): a call with four arguments (ebx, ecx, edx,
 * esi), the result as the kernel gives it (-errno on failure). Used by
 * lib/signal.c for rt_sigaction and friends.
 */
    .globl __syscall4
    .type __syscall4, @function
__syscall4:
    push %ebx
    push %esi
    mov 12(%esp), %eax
    mov 16(%esp), %ebx
    mov 20(%esp), %ecx
    mov 24(%esp), %edx
    mov 28(%esp), %esi
    int $0x80
    pop %esi
    pop %ebx
    ret

/*
 * Where a signal handler returns to (sa_restorer, set by sigaction): the
 * kernel's signal frame is just above. Without SA_SIGINFO the signal
 * number is still on the stack.
 */
    .globl __sig_restore
    .type __sig_restore, @function
__sig_restore:
    pop %eax
    mov $SYS_SIGRETURN, %eax
    int $0x80

    .globl __sig_restore_rt
    .type __sig_restore_rt, @function
__sig_restore_rt:
    mov $SYS_RT_SIGRETURN, %eax
    int $0x80

/* RoxyOS-only calls */
SYSCALL(getkey,      SYS_ROXY_GETKEY)     /* raw key, no echo */
SYSCALL(sys_sleep,   SYS_ROXY_SLEEP)      /* milliseconds */
SYSCALL_RAW(uptime_ms, SYS_ROXY_UPTIME)
SYSCALL(tcsetpgrp,   SYS_ROXY_TCSETPGRP)  /* pgid that gets Ctrl+C (0 = none) */
SYSCALL_RAW(tcgetpgrp, SYS_ROXY_TCGETPGRP)
SYSCALL(procinfo,    SYS_ROXY_PROCINFO)   /* slot, &info -> 1 / 0 free / -1 past the end */
SYSCALL(meminfo,     SYS_ROXY_MEMINFO)    /* &info */
SYSCALL(statfs,      SYS_ROXY_STATFS)     /* path, &info */
SYSCALL(pciinfo,     SYS_ROXY_PCIINFO)    /* index, &info */
SYSCALL(reboot,      SYS_ROXY_REBOOT)     /* REBOOT_RESTART / REBOOT_POWEROFF */
SYSCALL(sys_isatty,  SYS_ROXY_ISATTY)     /* fd -> 1, or -1 (ENOTTY, EBADF) */
SYSCALL(netinfo,     SYS_ROXY_NETINFO)    /* index, &info */
SYSCALL(arpinfo,     SYS_ROXY_ARPINFO)    /* slot, &info -> 1 / 0 free / -1 past the end */
SYSCALL(netconfig,   SYS_ROXY_NETCONFIG)  /* ifname, &config */
SYSCALL(sockinfo,    SYS_ROXY_SOCKINFO)   /* index, &info -> 0 / -1 past the end */
