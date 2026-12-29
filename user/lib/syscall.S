/*
 * System call wrappers. The numbers are Linux's: sysnum.h for i386,
 * sysnum64.h for x86-64 (kernel/include/uapi); the RoxyOS-only calls, from
 * SYS_ROXY_BASE, are the same in both.
 *
 * i386: int 0x80, eax = number, ebx/ecx/edx = arguments, result in eax.
 * ebx is callee-saved in the C ABI, so it is saved around the trap (the
 * arguments are then at 8(%esp)).
 * x86-64: syscall, rax = number, rdi/rsi/rdx/r10/r8/r9 = arguments, result
 * in rax; rcx and r11 are lost. That is where a C call has its arguments
 * already, but for the fourth (rcx).
 * Every wrapper loads all the argument registers; the kernel ignores the
 * ones a call does not take.
 *
 * The kernel reports failure as -errno (-4095..-1). SYSCALL turns that into
 * the C convention: errno = code, return -1. SYSCALL_RAW passes the result
 * through for calls that cannot fail and whose result may look negative
 * (times).
 *
 * GNU as syntax, run through the C preprocessor: gcc builds it on the host
 * and tcc inside RoxyOS (the self-hosted libc, /usr/src/libc; the headers
 * are installed in /usr/include).
 */

#include "sysnum.h"

#ifdef __x86_64__

#include "sysnum64.h"

#define NR(call) SYS64_##call

#define TRAP(nr) \
    mov %rcx, %r10; \
    mov $(nr), %eax; \
    syscall

#define CHECK_ERROR \
    cmp $-4095, %rax; \
    jae __syscall_error

#else

#define NR(call) SYS_##call

#define TRAP(nr) \
    push %ebx; \
    mov $(nr), %eax; \
    mov 8(%esp), %ebx; \
    mov 12(%esp), %ecx; \
    mov 16(%esp), %edx; \
    int $0x80; \
    pop %ebx

#define CHECK_ERROR \
    cmp $-4095, %eax; \
    jae __syscall_error

#endif

#define SYSCALL(name, nr) \
    .globl name; \
    .type name, @function; \
name: \
    TRAP(nr); \
    CHECK_ERROR; \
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
#ifdef __x86_64__
    mov %eax, errno(%rip)
    mov $-1, %rax
#else
    mov %eax, errno
    mov $-1, %eax
#endif
    ret

/* Linux calls */
SYSCALL(write,       NR(WRITE))      /* fd, buf, len */
SYSCALL(open,        NR(OPEN))       /* path, flags, mode */
SYSCALL(read,        NR(READ))       /* fd, buf, len */
SYSCALL(close,       NR(CLOSE))      /* fd */
SYSCALL_RAW(_exit,   NR(EXIT))       /* code (does not return) */
SYSCALL(fork,        NR(FORK))
SYSCALL(execve,      NR(EXECVE))     /* path, argv, envp */
SYSCALL_RAW(getpid,  NR(GETPID))
SYSCALL_RAW(__brk,   NR(BRK))        /* addr -> break after the call (lib/malloc.c sbrk) */
SYSCALL(lseek,       NR(LSEEK))      /* fd, offset, whence */
SYSCALL(stat,        NR(STAT))       /* path, &st */
SYSCALL(fstat,       NR(FSTAT))      /* fd, &st */
SYSCALL(readlink,    NR(READLINK))   /* path, buf, size -> length, no NUL */
SYSCALL(uname,       NR(UNAME))      /* &utsname */
SYSCALL_RAW(getuid,  NR(GETUID))
SYSCALL_RAW(geteuid, NR(GETEUID))
SYSCALL_RAW(getgid,  NR(GETGID))
SYSCALL_RAW(getegid, NR(GETEGID))
SYSCALL(kill,        NR(KILL))       /* pid, sig */
SYSCALL(sched_yield, NR(SCHED_YIELD))
SYSCALL(mkdir,       NR(MKDIR))      /* path, mode */
SYSCALL(unlink,      NR(UNLINK))     /* path */
SYSCALL(rmdir,       NR(RMDIR))      /* path */
SYSCALL(rename,      NR(RENAME))     /* old, new */
SYSCALL(utimes,      NR(UTIMES))     /* path, struct timeval[2] or NULL */
SYSCALL(chdir,       NR(CHDIR))      /* path */
SYSCALL(__getcwd,    NR(GETCWD))     /* buf, size -> length with the NUL */
SYSCALL(getdents64,  NR(GETDENTS64)) /* fd, buf, size -> bytes, 0 at the end */
SYSCALL(dup,         NR(DUP))        /* fd */
SYSCALL(dup2,        NR(DUP2))       /* fd, newfd */
SYSCALL(pipe,        NR(PIPE))       /* int fds[2] */
SYSCALL_RAW(__time,  NR(TIME))       /* &t or 0 -> seconds since 1970 */
SYSCALL(setpgid,     NR(SETPGID))    /* pid, pgid (0 = self / own pid) */
SYSCALL(getpgid,     NR(GETPGID))    /* pid (0 = self) */
SYSCALL(poll,        NR(POLL))       /* fds, nfds, timeout_ms -> ready count */
SYSCALL(fcntl,       NR(FCNTL))      /* fd, F_*, arg */
SYSCALL(ioctl,       NR(IOCTL))      /* fd, request, arg */
SYSCALL(pause,       NR(PAUSE))      /* -> -1, errno EINTR after a handler */
SYSCALL_RAW(alarm,   NR(ALARM))      /* seconds -> seconds left on the old alarm */

#ifdef __x86_64__

SYSCALL(lstat,       NR(LSTAT))      /* path, &st */

/* waitpid(pid, &status, options) = wait4(pid, &status, options, NULL) */
    .globl waitpid
    .type waitpid, @function
waitpid:
    xor %ecx, %ecx
    TRAP(NR(WAIT4))
    CHECK_ERROR
    ret

/* Sockets have calls of their own; i386 goes through socketcall (lib/socket.c). */
SYSCALL(socket,      NR(SOCKET))
SYSCALL(bind,        NR(BIND))
SYSCALL(connect,     NR(CONNECT))
SYSCALL(listen,      NR(LISTEN))
SYSCALL(accept,      NR(ACCEPT))
SYSCALL(sendto,      NR(SENDTO))
SYSCALL(recvfrom,    NR(RECVFROM))
SYSCALL(shutdown,    NR(SHUTDOWN))
SYSCALL(getsockname, NR(GETSOCKNAME))
SYSCALL(getpeername, NR(GETPEERNAME))
SYSCALL(setsockopt,  NR(SETSOCKOPT))
SYSCALL(getsockopt,  NR(GETSOCKOPT))

#else

SYSCALL(lstat,       NR(STAT))       /* path, &st (the kernel has no symbolic links) */
SYSCALL(waitpid,     NR(WAITPID))    /* pid, &status, options */
SYSCALL(socketcall,  NR(SOCKETCALL)) /* SOCKOP_*, args[] (lib/socket.c) */

#endif

/*
 * __syscall4(nr, a, b, c, d): a call with four arguments, the result as
 * the kernel gives it (-errno on failure). Used by lib/signal.c for
 * rt_sigaction and friends.
 */
#ifdef __x86_64__
    .globl __syscall4
    .type __syscall4, @function
__syscall4:
    mov %rdi, %rax
    mov %rsi, %rdi
    mov %rdx, %rsi
    mov %rcx, %rdx
    mov %r8, %r10
    syscall
    ret
#else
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
#endif

/*
 * Where a signal handler returns to (sa_restorer, set by sigaction): the
 * kernel's signal frame is just above. Without SA_SIGINFO the signal
 * number is still on the stack. x86-64 has rt frames only, so there the
 * two are the same.
 */
#ifdef __x86_64__
    .globl __sig_restore
    .type __sig_restore, @function
    .globl __sig_restore_rt
    .type __sig_restore_rt, @function
__sig_restore:
__sig_restore_rt:
    mov $NR(RT_SIGRETURN), %eax
    syscall
#else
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
#endif

/* RoxyOS-only calls */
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
