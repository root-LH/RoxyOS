#ifndef ABI64_H
#define ABI64_H

#include "types.h"
#include "uapi/abi.h"

/*
 * Structures of the x86-64 ABI whose layout differs from i386's (uapi/abi.h
 * has those, and the ones that are the same in both). Only the kernel uses
 * these: kernel/syscall.c and signal.c convert between them and what the
 * common code works with, depending on which ABI the process has
 * (process_is_native). All fields have fixed widths, so the checks below
 * hold in the i386 kernel too, where nothing uses them.
 *
 * struct timespec is linux_timespec64 (uapi/abi.h).
 */
struct timeval64
{
    int64_t tv_sec;
    int64_t tv_usec;
};

struct iovec_n64
{
    uint64_t iov_base;
    uint64_t iov_len;
};

struct msghdr_n64
{
    uint64_t msg_name;
    uint32_t msg_namelen;
    uint32_t pad0;
    uint64_t msg_iov;
    uint64_t msg_iovlen;
    uint64_t msg_control;
    uint64_t msg_controllen;
    int32_t msg_flags;
    uint32_t pad1;
};

struct stat_n64
{
    uint64_t st_dev;
    uint64_t st_ino;
    uint64_t st_nlink;
    uint32_t st_mode;
    uint32_t st_uid;
    uint32_t st_gid;
    uint32_t pad0;
    uint64_t st_rdev;
    int64_t  st_size;
    int64_t  st_blksize;
    int64_t  st_blocks;
    int64_t  st_atime, st_atime_nsec;
    int64_t  st_mtime, st_mtime_nsec;
    int64_t  st_ctime, st_ctime_nsec;
    int64_t  unused[3];
};

struct statfs_n64
{
    int64_t  f_type;
    int64_t  f_bsize;
    uint64_t f_blocks, f_bfree, f_bavail;
    uint64_t f_files, f_ffree;
    int32_t  f_fsid[2];
    int64_t  f_namelen;
    int64_t  f_frsize;
    int64_t  f_flags;
    int64_t  f_spare[4];
};

struct sysinfo_n64
{
    int64_t  uptime;
    uint64_t loads[3];
    uint64_t totalram, freeram, sharedram, bufferram;
    uint64_t totalswap, freeswap;
    uint16_t procs, pad;
    uint32_t pad1;
    uint64_t totalhigh, freehigh;
    uint32_t mem_unit;
    uint32_t pad2;
};

/* struct rusage: two timevals and 14 longs, all zeros (nothing is measured). */
#define RUSAGE_N64_SIZE 144

struct k_sigaction_n64
{
    uint64_t handler;
    uint64_t flags;
    uint64_t restorer;
    uint64_t mask;
};

struct stack_n64
{
    uint64_t ss_sp;
    int32_t  ss_flags;
    uint32_t pad;
    uint64_t ss_size;
};

struct robust_list_head_n64
{
    uint64_t next;
    int64_t  futex_offset;
    uint64_t list_op_pending;
};

/* The union is 8-byte aligned: it starts at 16, not 12 as on i386. */
struct siginfo_n64
{
    int32_t signo, err, code, pad;
    union
    {
        int32_t fill[28];
        struct { int32_t pid; uint32_t uid; uint64_t value; } rt;       /* kill, sigqueue */
        struct { int32_t pid; uint32_t uid; int32_t status; int32_t pad; int64_t utime, stime; } chld;
        struct { uint64_t addr; } fault;
    };
};

/* A siginfo_t as the process sees it, i386 or x86-64. */
typedef union
{
    siginfo_t ia32;
    struct siginfo_n64 native;
} user_siginfo_t;

struct sigcontext_n64
{
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp, rip, rflags;
    uint16_t cs, gs, fs, ss;
    uint64_t err, trapno, oldmask, cr2;
    uint64_t fpstate;           /* user address of the fxsave image, 0 = none */
    uint64_t reserved[8];
};

struct ucontext_n64
{
    uint64_t uc_flags;
    uint64_t uc_link;
    struct stack_n64 uc_stack;
    struct sigcontext_n64 uc_mcontext;
    uint64_t uc_sigmask;
};

_Static_assert(sizeof(struct stat_n64) == 144 && __builtin_offsetof(struct stat_n64, st_size) == 48,
               "struct stat must match Linux x86-64");
_Static_assert(sizeof(struct statfs_n64) == 120, "struct statfs must match Linux x86-64");
_Static_assert(sizeof(struct sysinfo_n64) == 112, "struct sysinfo must match Linux x86-64");
_Static_assert(sizeof(struct k_sigaction_n64) == 32, "struct k_sigaction must match Linux x86-64");
_Static_assert(sizeof(struct stack_n64) == 24, "stack_t must match Linux x86-64");
_Static_assert(sizeof(struct siginfo_n64) == 128, "siginfo_t must match Linux x86-64");
_Static_assert(sizeof(struct sigcontext_n64) == 256, "struct sigcontext must match Linux x86-64");

#endif
