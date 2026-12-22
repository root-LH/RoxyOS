#ifndef ROXY_SYSNUM64_H
#define ROXY_SYSNUM64_H

/*
 * System call numbers of x86-64 programs (the `syscall` instruction, rax =
 * number, rdi/rsi/rdx/r10/r8/r9 = arguments, -errno on failure; rcx and
 * r11 are lost), exactly Linux x86-64's. What each call does is in
 * sysnum.h, which has the i386 numbers; the kernel implements both with
 * the same functions (kernel/syscall.c).
 */
#define SYS64_READ              0
#define SYS64_WRITE             1
#define SYS64_OPEN              2
#define SYS64_CLOSE             3
#define SYS64_STAT              4
#define SYS64_FSTAT             5
#define SYS64_LSTAT             6
#define SYS64_POLL              7
#define SYS64_LSEEK             8
#define SYS64_MMAP              9   /* mmap(addr, len, prot, flags, fd, offset in bytes) */
#define SYS64_MPROTECT         10
#define SYS64_MUNMAP           11
#define SYS64_BRK              12
#define SYS64_RT_SIGACTION     13
#define SYS64_RT_SIGPROCMASK   14
#define SYS64_RT_SIGRETURN     15   /* the only sigreturn: every frame is an rt frame */
#define SYS64_IOCTL            16
#define SYS64_PREAD64          17   /* pread64(fd, buf, len, offset) */
#define SYS64_PWRITE64         18
#define SYS64_READV            19
#define SYS64_WRITEV           20
#define SYS64_ACCESS           21
#define SYS64_PIPE             22
#define SYS64_SELECT           23
#define SYS64_SCHED_YIELD      24
#define SYS64_MREMAP           25
#define SYS64_MSYNC            26
#define SYS64_MADVISE          28
#define SYS64_DUP              32
#define SYS64_DUP2             33
#define SYS64_PAUSE            34
#define SYS64_NANOSLEEP        35
#define SYS64_GETITIMER        36
#define SYS64_ALARM            37
#define SYS64_SETITIMER        38
#define SYS64_GETPID           39
#define SYS64_SENDFILE         40
#define SYS64_SOCKET           41
#define SYS64_CONNECT          42
#define SYS64_ACCEPT           43
#define SYS64_SENDTO           44
#define SYS64_RECVFROM         45
#define SYS64_SENDMSG          46
#define SYS64_RECVMSG          47
#define SYS64_SHUTDOWN         48
#define SYS64_BIND             49
#define SYS64_LISTEN           50
#define SYS64_GETSOCKNAME      51
#define SYS64_GETPEERNAME      52
#define SYS64_SETSOCKOPT       54
#define SYS64_GETSOCKOPT       55
#define SYS64_SOCKETPAIR       53
#define SYS64_CLONE            56   /* clone(flags, stack, &ptid, &ctid, tls): not i386's order */
#define SYS64_FORK             57
#define SYS64_VFORK            58
#define SYS64_EXECVE           59
#define SYS64_EXIT             60
#define SYS64_WAIT4            61
#define SYS64_KILL             62
#define SYS64_UNAME            63
#define SYS64_FCNTL            72
#define SYS64_FSYNC            74
#define SYS64_FDATASYNC        75
#define SYS64_TRUNCATE         76
#define SYS64_FTRUNCATE        77
#define SYS64_GETCWD           79
#define SYS64_CHDIR            80
#define SYS64_RENAME           82
#define SYS64_MKDIR            83
#define SYS64_RMDIR            84
#define SYS64_UNLINK           87
#define SYS64_READLINK         89
#define SYS64_CHMOD            90
#define SYS64_FCHMOD           91
#define SYS64_CHOWN            92
#define SYS64_FCHOWN           93
#define SYS64_LCHOWN           94
#define SYS64_UMASK            95
#define SYS64_GETTIMEOFDAY     96
#define SYS64_GETRLIMIT        97
#define SYS64_GETRUSAGE        98
#define SYS64_SYSINFO          99
#define SYS64_GETUID          102
#define SYS64_GETGID          104
#define SYS64_GETEUID         107
#define SYS64_GETEGID         108
#define SYS64_SETPGID         109
#define SYS64_GETPPID         110
#define SYS64_GETPGRP         111
#define SYS64_GETGROUPS       115
#define SYS64_GETRESUID       118
#define SYS64_GETRESGID       120
#define SYS64_GETPGID         121
#define SYS64_RT_SIGPENDING   127
#define SYS64_RT_SIGTIMEDWAIT 128
#define SYS64_RT_SIGQUEUEINFO 129
#define SYS64_RT_SIGSUSPEND   130
#define SYS64_SIGALTSTACK     131
#define SYS64_STATFS          137
#define SYS64_FSTATFS         138
#define SYS64_PRCTL           157
#define SYS64_ARCH_PRCTL      158   /* arch_prctl(ARCH_SET_FS ..., addr): TLS */
#define SYS64_SYNC            162
#define SYS64_GETTID          186
#define SYS64_GETXATTR        191   /* no extended attributes: -EOPNOTSUPP */
#define SYS64_LGETXATTR       192
#define SYS64_FGETXATTR       193
#define SYS64_LISTXATTR       194
#define SYS64_LLISTXATTR      195
#define SYS64_FLISTXATTR      196
#define SYS64_TKILL           200
#define SYS64_TIME            201
#define SYS64_FUTEX           202
#define SYS64_SCHED_GETAFFINITY 204
#define SYS64_GETDENTS64      217
#define SYS64_SET_TID_ADDRESS 218
#define SYS64_FADVISE64       221
#define SYS64_CLOCK_GETTIME   228
#define SYS64_CLOCK_GETRES    229
#define SYS64_CLOCK_NANOSLEEP 230
#define SYS64_EXIT_GROUP      231
#define SYS64_TGKILL          234
#define SYS64_UTIMES          235
#define SYS64_WAITID          247
#define SYS64_OPENAT          257
#define SYS64_MKDIRAT         258
#define SYS64_FCHOWNAT        260
#define SYS64_FUTIMESAT       261
#define SYS64_NEWFSTATAT      262
#define SYS64_UNLINKAT        263
#define SYS64_RENAMEAT        264
#define SYS64_READLINKAT      267
#define SYS64_FCHMODAT        268
#define SYS64_FACCESSAT       269
#define SYS64_PSELECT6        270
#define SYS64_PPOLL           271
#define SYS64_SET_ROBUST_LIST 273
#define SYS64_GET_ROBUST_LIST 274
#define SYS64_UTIMENSAT       280
#define SYS64_ACCEPT4         288
#define SYS64_DUP3            292
#define SYS64_PIPE2           293
#define SYS64_RT_TGSIGQUEUEINFO 297
#define SYS64_PRLIMIT64       302
#define SYS64_RENAMEAT2       316
#define SYS64_GETRANDOM       318
#define SYS64_MEMBARRIER      324
#define SYS64_STATX           332

#define SYS64_RSEQ            334   /* -ENOSYS, quietly: glibc does without */
#define SYS64_CLONE3          435
#define SYS64_FACCESSAT2      439

#define SYSCALL_LINUX64_COUNT 512

/* arch_prctl() codes */
#define ARCH_SET_GS 0x1001
#define ARCH_SET_FS 0x1002
#define ARCH_GET_FS 0x1003      /* stores the base at addr (8 bytes) */
#define ARCH_GET_GS 0x1004

#endif
