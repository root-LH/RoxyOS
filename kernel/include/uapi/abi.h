#ifndef ROXY_ABI_H
#define ROXY_ABI_H

/*
 * Kernel <-> user ABI, shared by the kernel and user/ (libc).
 * Plain C types only: this header is compiled on both sides.
 *
 * System calls of i386 programs: int 0x80, eax = number (sysnum.h), args in
 * ebx, ecx, edx, esi, edi, ebp, the result in eax. Of x86-64 programs: the
 * syscall instruction, rax = number (sysnum64.h), args in rdi, rsi, rdx,
 * r10, r8, r9, the result in rax. Numbers, structures and flag values
 * follow Linux, so its programs can run (ROADMAP 10). On failure the
 * result is -errno (one of the E* codes below, -4095..-1); the libc
 * wrappers turn that into -1 and set errno, so user code still checks for -1.
 */

#include "sysnum.h"   /* SYS_* numbers (Linux i386 where Linux has the call) */

/*
 * Fields whose width is the ABI's, not the compiler's. User programs see
 * these as plain long, unsigned long and pointer types: 32 bits in an i386
 * program, 64 in an x86-64 one, which with the x86-64 cases below gives
 * each its own Linux layout. In the x86-64 kernel (__KERNEL__) this header
 * describes the ia32 side, so it builds the same structures with ia32
 * widths (a pointer is then a 32-bit user address); the x86-64 layouts it
 * converts from and to are in abi64.h.
 */
#if defined(__KERNEL__) && defined(__x86_64__)
typedef int             __abi_long;
typedef unsigned int    __abi_ulong;
typedef unsigned int    __abi_uptr;         /* any user pointer */
typedef unsigned int    __abi_sighandler;
typedef unsigned int    __abi_sigrestorer;
#else
typedef long            __abi_long;
typedef unsigned long   __abi_ulong;
typedef void           *__abi_uptr;
typedef void          (*__abi_sighandler)(int);
typedef void          (*__abi_sigrestorer)(void);
#endif

/*
 * Error codes (errno). Numbered as on Linux so ported code that prints
 * or compares them behaves the same. A system call fails with -E*.
 */
#define EPERM            1  /* Operation not permitted */
#define ENOENT           2  /* No such file or directory */
#define ESRCH            3  /* No such process */
#define EINTR            4  /* Interrupted system call */
#define EIO              5  /* I/O error */
#define ENXIO            6  /* No such device or address */
#define E2BIG            7  /* Argument list too long */
#define ENOEXEC          8  /* Exec format error */
#define EBADF            9  /* Bad file descriptor */
#define ECHILD          10  /* No child processes */
#define EAGAIN          11  /* Resource temporarily unavailable */
#define EWOULDBLOCK     EAGAIN
#define ENOMEM          12  /* Out of memory */
#define EACCES          13  /* Permission denied */
#define EFAULT          14  /* Bad address */
#define EBUSY           16  /* Device or resource busy */
#define EEXIST          17  /* File exists */
#define EXDEV           18  /* Cross-device link */
#define ENODEV          19  /* No such device */
#define ENOTDIR         20  /* Not a directory */
#define EISDIR          21  /* Is a directory */
#define EINVAL          22  /* Invalid argument */
#define ENFILE          23  /* Too many open files in system */
#define EMFILE          24  /* Too many open files */
#define ENOTTY          25  /* Not a terminal */
#define ETXTBSY         26  /* Text file busy: the program is running */
#define EFBIG           27  /* File too large */
#define ENOSPC          28  /* No space left on device */
#define ESPIPE          29  /* Illegal seek */
#define EROFS           30  /* Read-only file system */
#define EMLINK          31  /* Too many links */
#define EPIPE           32  /* Broken pipe */
#define EDOM            33  /* Math argument out of domain */
#define ERANGE          34  /* Result out of range */
#define ENAMETOOLONG    36  /* File name too long */
#define ENOSYS          38  /* Function not implemented */
#define ENOTEMPTY       39  /* Directory not empty */
#define EBADMSG         74  /* Bad message */
#define EOVERFLOW       75  /* Value too large for defined data type */
#define ENOTSOCK        88  /* Socket operation on non-socket */
#define EDESTADDRREQ    89  /* Destination address required */
#define EMSGSIZE        90  /* Message too long */
#define EPROTOTYPE      91  /* Protocol wrong type for socket */
#define ENOPROTOOPT     92  /* Protocol not available */
#define EPROTONOSUPPORT 93  /* Protocol not supported */
#define EOPNOTSUPP      95  /* Operation not supported */
#define EAFNOSUPPORT    97  /* Address family not supported by protocol */
#define EADDRINUSE      98  /* Address already in use */
#define EADDRNOTAVAIL   99  /* Cannot assign requested address */
#define ENETDOWN       100  /* Network is down */
#define ENETUNREACH    101  /* Network is unreachable */
#define ECONNABORTED   103  /* Software caused connection abort */
#define ECONNRESET     104  /* Connection reset by peer */
#define EISCONN        106  /* Transport endpoint is already connected */
#define ENOTCONN       107  /* Transport endpoint is not connected */
#define ETIMEDOUT      110  /* Connection timed out */
#define ECONNREFUSED   111  /* Connection refused */
#define EHOSTUNREACH   113  /* No route to host */
#define EALREADY       114  /* Operation already in progress */
#define EINPROGRESS    115  /* Operation now in progress */

/* Largest code; results in [-ERRNO_MAX, -1] are errors. */
#define ERRNO_MAX     4095

/* Standard file descriptors (the console) */
#define STDIN_FILENO  0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2

/* open() flags */
#define O_RDONLY  0x000
#define O_WRONLY  0x001
#define O_RDWR    0x002
#define O_ACCMODE 0x003
#define O_CREAT   0x040
#define O_TRUNC   0x200
#define O_EXCL    0x080   /* with O_CREAT: fail with EEXIST if the file is there */
#define O_APPEND  0x400
#define O_NONBLOCK 0x800  /* reads/writes/accept/connect fail with EAGAIN (EINPROGRESS) instead of waiting */
#define O_LARGEFILE 0x8000    /* accepted and ignored (files are below 4 GB anyway) */
#define O_DIRECTORY 0x10000   /* fail with ENOTDIR unless it is a directory */
#define O_NOFOLLOW  0x20000   /* accepted and ignored (there are no symbolic links) */
#define O_CLOEXEC   0x80000   /* the new descriptor gets FD_CLOEXEC */

/* *at() calls: the directory argument meaning "the working directory", and flags. */
#define AT_REMOVEDIR  0x200     /* unlinkat(): a directory */
#define RENAME_NOREPLACE 1      /* renameat2() */
#define AT_FDCWD            (-100)
#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_EMPTY_PATH       0x1000  /* an empty path means the descriptor itself */

/* access() modes */
#define F_OK 0
#define X_OK 1
#define W_OK 2
#define R_OK 4

/* fcntl() commands */
#define F_DUPFD    0      /* arg: lowest descriptor to use -> new fd */
#define F_GETFD    1      /* -> FD_CLOEXEC or 0 */
#define F_SETFD    2      /* arg: FD_CLOEXEC or 0 */
#define F_GETFL    3      /* -> O_* the file was opened with (O_NONBLOCK, O_APPEND as set now) */
#define F_SETFL    4      /* arg: O_NONBLOCK and O_APPEND; other bits are ignored */
#define F_DUPFD_CLOEXEC 1030  /* F_DUPFD, and the copy gets FD_CLOEXEC */
#define FD_CLOEXEC 1      /* the descriptor is closed by execve */

/*
 * poll(): one descriptor to watch. events says what to wait for (POLLIN,
 * POLLOUT); revents says what happened. POLLERR, POLLHUP and POLLNVAL
 * (fd not open) are reported even if not asked for. A negative fd is
 * skipped (revents 0).
 */
#define POLLIN     0x001  /* data to read, end of file, or a connection to accept */
#define POLLPRI    0x002  /* (never reported) */
#define POLLOUT    0x004  /* a write would not wait */
#define POLLERR    0x008  /* an error is pending (socket), or no reader (pipe write end) */
#define POLLHUP    0x010  /* the other end is gone: pipe without writers, connection closed */
#define POLLNVAL   0x020  /* fd is not open */

/* Most entries one poll() takes. */
#define POLL_MAX_FDS 64

struct pollfd
{
    int fd;
    short events;
    short revents;
};

/* lseek() whence */
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

/* waitpid() / wait4() options */
#define WNOHANG   1
#define WUNTRACED 2     /* also report children stopped by a signal */
#define WSTOPPED  WUNTRACED
#define WCONTINUED 8    /* also report children continued by SIGCONT */
#define WEXITED   4     /* waitid(): report children that ended */
#define WNOWAIT   0x01000000    /* waitid(): leave the child to be waited for again */

/* waitid(idtype, ...) */
#define P_ALL  0
#define P_PID  1
#define P_PGID 2

/*
 * waitpid() / wait4() status, as on Linux: WEXIT_STATUS(code) for a child
 * that called exit (code & 0xFF), WTERM_STATUS(sig) for one ended by a
 * signal, and, with WUNTRACED, WSTOP_STATUS(sig) for a stopped child.
 * <sys/wait.h> has the usual WIFEXITED() ... macros to take it apart.
 */
#define WEXIT_STATUS(code) (((code) & 0xFF) << 8)
#define WTERM_STATUS(sig)  ((sig) & 0x7F)
#define WSTOP_STATUS(sig)  (0x7F | ((sig) << 8))
#define WCONT_STATUS       0xFFFF  /* WCONTINUED: the child was continued */

/*
 * stat(): Linux's struct stat (i386: the one of system calls 106/108). The
 * type is in st_mode & S_IFMT. There are no owners or permissions: uid
 * and gid are 0 and the permission bits are fixed per type (0755 for
 * files and directories, 0666 for devices, 0600 for pipes and sockets).
 * Times are seconds since 1970-01-01 of the RTC's (local) clock.
 */
#define S_IFMT   0170000
#define S_IFSOCK 0140000
#define S_IFREG  0100000
#define S_IFDIR  0040000
#define S_IFCHR  0020000
#define S_IFIFO  0010000

#define S_ISREG(m)  (((m) & S_IFMT) == S_IFREG)
#define S_ISDIR(m)  (((m) & S_IFMT) == S_IFDIR)
#define S_ISCHR(m)  (((m) & S_IFMT) == S_IFCHR)
#define S_ISFIFO(m) (((m) & S_IFMT) == S_IFIFO)
#define S_ISSOCK(m) (((m) & S_IFMT) == S_IFSOCK)

#if defined(__x86_64__) && !defined(__KERNEL__)
/* Linux x86-64's (struct stat_n64 in the kernel's abi64.h): the same fields in another order. */
struct stat
{
    unsigned long  st_dev;
    unsigned long  st_ino;
    unsigned long  st_nlink;
    unsigned int   st_mode;
    unsigned int   st_uid;
    unsigned int   st_gid;
    unsigned int   __pad0;
    unsigned long  st_rdev;
    unsigned long  st_size;
    unsigned long  st_blksize;
    unsigned long  st_blocks;
    long           st_atime;
    unsigned long  st_atime_nsec;
    long           st_mtime;
    unsigned long  st_mtime_nsec;
    long           st_ctime;
    unsigned long  st_ctime_nsec;
    long           __unused[3];
};
#else
struct stat
{
    __abi_ulong    st_dev;          /* which mounted file system (0 = pipe, socket) */
    __abi_ulong    st_ino;
    unsigned short st_mode;         /* S_IF* | permission bits */
    unsigned short st_nlink;
    unsigned short st_uid;
    unsigned short st_gid;
    __abi_ulong    st_rdev;
    __abi_ulong    st_size;
    __abi_ulong    st_blksize;      /* preferred I/O size */
    __abi_ulong    st_blocks;       /* 512-byte units */
    __abi_long     st_atime;        /* = st_mtime: access times are not kept */
    __abi_ulong    st_atime_nsec;
    __abi_long     st_mtime;        /* contents last changed */
    __abi_ulong    st_mtime_nsec;
    __abi_long     st_ctime;        /* contents or inode last changed */
    __abi_ulong    st_ctime_nsec;
    __abi_ulong    __unused4;
    __abi_ulong    __unused5;
};
#endif

/*
 * stat64/lstat64/fstat64/fstatat64 (195/196/197/300): Linux i386 struct
 * stat64, 64-bit sizes and inode numbers. Filled from the same values as
 * struct stat. (On i386 a long long field is 4-byte aligned.)
 */
struct stat64
{
    unsigned long long st_dev;
    unsigned char      __pad0[4];
    __abi_ulong        __st_ino;    /* low 32 bits of st_ino */
    unsigned int       st_mode;
    unsigned int       st_nlink;
    __abi_ulong        st_uid;
    __abi_ulong        st_gid;
    unsigned long long st_rdev;
    unsigned char      __pad3[4];
    long long          st_size;
    __abi_ulong        st_blksize;
    unsigned long long st_blocks;
    __abi_ulong        st_atime;
    __abi_ulong        st_atime_nsec;
    __abi_ulong        st_mtime;
    __abi_ulong        st_mtime_nsec;
    __abi_ulong        st_ctime;
    __abi_ulong        st_ctime_nsec;
    unsigned long long st_ino;
} __attribute__((packed, aligned(4)));

/*
 * statx (383): what musl asks first for stat(). Every basic field is
 * filled (stx_mask = STATX_BASIC_STATS) whatever the mask asks for; there
 * is no birth time.
 */
#define STATX_BASIC_STATS 0x7FF

struct statx_timestamp
{
    long long tv_sec;
    unsigned int tv_nsec;
    int __reserved;
};

struct statx
{
    unsigned int stx_mask;
    unsigned int stx_blksize;
    unsigned long long stx_attributes;
    unsigned int stx_nlink;
    unsigned int stx_uid;
    unsigned int stx_gid;
    unsigned short stx_mode;
    unsigned short __spare0;
    unsigned long long stx_ino;
    unsigned long long stx_size;
    unsigned long long stx_blocks;
    unsigned long long stx_attributes_mask;
    struct statx_timestamp stx_atime, stx_btime, stx_ctime, stx_mtime;
    unsigned int stx_rdev_major, stx_rdev_minor;
    unsigned int stx_dev_major, stx_dev_minor;
    unsigned long long __spare2[14];
};

/*
 * Clocks (clock_gettime, clock_nanosleep). REALTIME is the RTC's local
 * time advanced by the timer, MONOTONIC (and BOOTTIME) the time since
 * boot; both step in milliseconds. The CPU-time clocks are not there.
 */
#define CLOCK_REALTIME          0
#define CLOCK_MONOTONIC         1
#define CLOCK_MONOTONIC_RAW     4
#define CLOCK_REALTIME_COARSE   5
#define CLOCK_MONOTONIC_COARSE  6
#define CLOCK_BOOTTIME          7
#define TIMER_ABSTIME           1   /* clock_nanosleep: the time is a deadline */

/* The time types of the system calls: 32-bit (old calls) and 64-bit (the *_time64 ones). */
struct linux_timespec
{
    __abi_long tv_sec;
    __abi_long tv_nsec;
};

struct linux_timespec64
{
    long long tv_sec;
    long long tv_nsec;
};

struct linux_timeval
{
    __abi_long tv_sec;
    __abi_long tv_usec;
};

/* prctl() options */
#define PR_SET_NAME 15
#define PR_GET_NAME 16

/* utimensat: tv_nsec values meaning "the current time" and "leave it". */
#define UTIME_NOW   0x3fffffff
#define UTIME_OMIT  0x3ffffffe

/* sysinfo(): Linux layout (64 bytes, 112 on x86-64). Sizes in mem_unit bytes. */
struct linux_sysinfo
{
    __abi_long uptime;                /* seconds since boot */
    __abi_ulong loads[3];     /* 1, 5, 15 minute load averages << 16 */
    __abi_ulong totalram;
    __abi_ulong freeram;
    __abi_ulong sharedram;
    __abi_ulong bufferram;
    __abi_ulong totalswap;
    __abi_ulong freeswap;
    unsigned short procs;
    unsigned short pad;
    __abi_ulong totalhigh;
    __abi_ulong freehigh;
    unsigned int mem_unit;
    char reserved[20 - 2 * sizeof(__abi_long) - sizeof(int)];    /* 8 bytes, none on x86-64 */
};

/* setitimer(): the time left and the period (0 = once), 1 ms steps. */
struct linux_itimerval
{
    struct linux_timeval it_interval;
    struct linux_timeval it_value;
};

/* getrlimit(), prlimit64() */
#define RLIMIT_STACK   3
#define RLIMIT_CORE    4
#define RLIMIT_NOFILE  7
#define RLIM_NLIMITS   16

/* wait4(): resource usage of the child. Not measured: all zeros. */
struct linux_rusage
{
    struct linux_timeval ru_utime;
    struct linux_timeval ru_stime;
    __abi_long ru_other[14];          /* ru_maxrss ... ru_nivcsw */
};

/* uname() */
#define UTSNAME_LEN 65

struct utsname
{
    char sysname[UTSNAME_LEN];      /* "RoxyOS" */
    char nodename[UTSNAME_LEN];     /* "roxy" */
    char release[UTSNAME_LEN];
    char version[UTSNAME_LEN];
    char machine[UTSNAME_LEN];      /* "i686" */
    char domainname[UTSNAME_LEN];   /* "(none)" */
};

/* Longest file name (one path component), without the NUL */
#define NAME_MAX 27

/*
 * getdents64(): the buffer is filled with records laid out like this
 * (Linux struct linux_dirent64), each d_reclen bytes long (a multiple
 * of 8). d_name is NUL-terminated. d_off is the position after the
 * entry.
 */
#define DT_UNKNOWN 0
#define DT_FIFO    1
#define DT_CHR     2
#define DT_DIR     4
#define DT_REG     8
#define DT_SOCK    12

struct linux_dirent64
{
    unsigned long long d_ino;
    long long          d_off;
    unsigned short     d_reclen;
    unsigned char      d_type;      /* DT_* */
    char               d_name[];
};

/* Offset of d_name in a record (sizeof would add padding). */
#define DIRENT64_NAME_OFFSET 19

/*
 * mmap2(): zeroed memory (MAP_ANONYMOUS) or a regular file from
 * pgoff * 4096, private or shared; pages are filled when first touched.
 * Whatever is mapped can be read, except with PROT_NONE. Running code
 * needs PROT_EXEC on the x86-64 kernel (the i386 one cannot tell).
 * mprotect() changes it later. Mappings go between the brk heap and the
 * stack, top down.
 */
#define PROT_NONE     0x0
#define PROT_READ     0x1
#define PROT_WRITE    0x2
#define PROT_EXEC     0x4

#define MAP_SHARED    0x01
#define MAP_PRIVATE   0x02
#define MAP_TYPE      0x0F
#define MAP_FIXED     0x10
#define MAP_ANONYMOUS 0x20
#define MAP_ANON      MAP_ANONYMOUS
#define MAP_NORESERVE 0x4000    /* may be larger than the free memory */
#define MAP_FIXED_NOREPLACE 0x100000    /* at addr, or -EEXIST */
#define MAP_FAILED    ((void *)-1)

/* mremap() flags */
#define MREMAP_MAYMOVE 1

/* msync() flags */
#define MS_ASYNC      1
#define MS_INVALIDATE 2
#define MS_SYNC       4

/* madvise() */
#define MADV_NORMAL      0
#define MADV_RANDOM      1
#define MADV_SEQUENTIAL  2
#define MADV_WILLNEED    3
#define MADV_DONTNEED    4
#define MADV_HUGEPAGE    14
#define MADV_NOHUGEPAGE  15
#define MADV_DONTDUMP    16
#define MADV_DODUMP      17

/* getrandom() flags */
#define GRND_NONBLOCK 0x1
#define GRND_RANDOM   0x2
#define GRND_INSECURE 0x4

/* readv()/writev(): one buffer. At most IOV_MAX of them per call. */
struct iovec
{
    __abi_uptr iov_base;
    __abi_ulong iov_len;
};

#define IOV_MAX 1024

/*
 * ioctl() on the console (/dev/tty; anything else is -ENOTTY, except
 * FIONBIO which works on every descriptor). Linux i386 numbers.
 */
#define TCGETS      0x5401      /* struct termios *            */
#define TCSETS      0x5402      /* now                         */
#define TCSETSW     0x5403      /* after output drains (= now)  */
#define TCSETSF     0x5404      /* and throw away unread input  */
#define TCGETS2     0x802C542A  /* struct termios2 *           */
#define TCSETS2     0x402C542B
#define TCSETSW2    0x402C542C
#define TCSETSF2    0x402C542D
#define TCSBRK      0x5409      /* tcdrain / tcsendbreak: no-op */
#define TCXONC      0x540A      /* tcflow: no-op                */
#define TCFLSH      0x540B      /* tcflush(TCIFLUSH, ...)       */
#define TIOCSCTTY   0x540E      /* accepted, nothing to do      */
#define TIOCGPGRP   0x540F      /* pid_t *: foreground group (0 = none) */
#define TIOCSPGRP   0x5410      /* const pid_t *               */
#define TIOCGWINSZ  0x5413      /* struct winsize *: 25 x 80    */
#define TIOCSWINSZ  0x5414      /* ignored: the screen is fixed */
#define FIONREAD    0x541B      /* int *: bytes read() would return now */
#define TIOCNOTTY   0x5422      /* accepted, nothing to do      */
#define FIONBIO     0x5421      /* const int *: O_NONBLOCK on/off */

/* tcflush() / TCFLSH */
#define TCIFLUSH  0
#define TCOFLUSH  1
#define TCIOFLUSH 2

/* tcsetattr() actions (libc: TCSETS + action) */
#define TCSANOW   0
#define TCSADRAIN 1
#define TCSAFLUSH 2

/*
 * Terminal settings: the Linux kernel's struct termios (TCGETS/TCSETS
 * copy these 36 bytes; musl's bigger struct starts the same way).
 */
#define NCCS 19

typedef unsigned char cc_t;
typedef unsigned int speed_t;
typedef unsigned int tcflag_t;

struct termios
{
    tcflag_t c_iflag;
    tcflag_t c_oflag;
    tcflag_t c_cflag;
    tcflag_t c_lflag;
    cc_t c_line;
    cc_t c_cc[NCCS];
};

/* TCGETS2 / TCSETS2 */
struct termios2
{
    struct termios t;
    speed_t c_ispeed;
    speed_t c_ospeed;
};

/* c_cc[] */
#define VINTR    0      /* ^C  SIGINT (ISIG)               */
#define VQUIT    1      /* ^\  SIGQUIT                     */
#define VERASE   2      /* DEL erase a character (ICANON)  */
#define VKILL    3      /* ^U  erase the line              */
#define VEOF     4      /* ^D  end of file / hand over the line */
#define VTIME    5      /* raw: timeout, tenths of a second */
#define VMIN     6      /* raw: bytes a read waits for     */
#define VSWTC    7
#define VSTART   8
#define VSTOP    9
#define VSUSP    10     /* ^Z  SIGTSTP                      */
#define VEOL     11     /* extra end of line (0 = none)    */
#define VREPRINT 12     /* ^R  type the line again (IEXTEN) */
#define VDISCARD 13
#define VWERASE  14     /* ^W  erase a word (IEXTEN)       */
#define VLNEXT   15     /* ^V  next character literally (IEXTEN) */
#define VEOL2    16

/* c_iflag (octal, as Linux) */
#define IGNBRK  0000001
#define BRKINT  0000002
#define IGNPAR  0000004
#define PARMRK  0000010
#define INPCK   0000020
#define ISTRIP  0000040     /* clear the 8th bit           */
#define INLCR   0000100     /* NL -> CR                    */
#define IGNCR   0000200     /* drop CR                     */
#define ICRNL   0000400     /* CR -> NL (Enter sends CR)   */
#define IUCLC   0001000
#define IXON    0002000     /* accepted; no flow control   */
#define IXANY   0004000
#define IXOFF   0010000
#define IMAXBEL 0020000
#define IUTF8   0040000

/* c_oflag */
#define OPOST   0000001     /* process output ...          */
#define OLCUC   0000002
#define ONLCR   0000004     /* ... NL -> CR NL (else NL only moves down) */
#define OCRNL   0000010
#define ONOCR   0000020
#define ONLRET  0000040

/* c_cflag: stored, nothing to set on a screen */
#define CSIZE   0000060
#define CS8     0000060
#define CSTOPB  0000100
#define CREAD   0000200
#define PARENB  0000400
#define HUPCL   0002000
#define CLOCAL  0004000
#define CBAUD   0010017
#define B0      0000000
#define B9600   0000015
#define B38400  0000017

/* c_lflag */
#define ISIG    0000001     /* VINTR/VQUIT/VSUSP send signals    */
#define ICANON  0000002     /* lines, with erase/kill/EOF        */
#define ECHO    0000010
#define ECHOE   0000020     /* erase shown as "\b \b"            */
#define ECHOK   0000040
#define ECHONL  0000100     /* echo NL even without ECHO         */
#define NOFLSH  0000200     /* keep the input after a signal key */
#define TOSTOP  0000400
#define ECHOCTL 0001000     /* control characters shown as ^X    */
#define ECHOPRT 0002000
#define ECHOKE  0004000
#define IEXTEN  0100000     /* VWERASE, VREPRINT, VLNEXT          */

struct winsize
{
    unsigned short ws_row;
    unsigned short ws_col;
    unsigned short ws_xpixel;
    unsigned short ws_ypixel;
};

/*
 * set_thread_area(): a data segment for thread-local storage. entry_number
 * -1 picks a free one of 6, 7, 8 and stores it back; the program then
 * loads %gs with entry_number * 8 + 3.
 */
struct user_desc
{
    unsigned int entry_number;
    unsigned int base_addr;
    unsigned int limit;
    unsigned int flags;     /* USER_DESC_* */
};

#define USER_DESC_SEG_32BIT       0x01
#define USER_DESC_CONTENTS        0x06  /* 0 data, 1 expand-down data, 2 code */
#define USER_DESC_READ_EXEC_ONLY  0x08
#define USER_DESC_LIMIT_IN_PAGES  0x10
#define USER_DESC_SEG_NOT_PRESENT 0x20
#define USER_DESC_USEABLE         0x40

/* clone() flags (the low byte is the signal sent to the parent at exit: SIGCHLD). */
#define CLONE_VM             0x00000100
#define CLONE_FS             0x00000200
#define CLONE_FILES          0x00000400
#define CLONE_SIGHAND        0x00000800
#define CLONE_PIDFD          0x00001000
#define CLONE_PTRACE         0x00002000
#define CLONE_VFORK          0x00004000
#define CLONE_PARENT         0x00008000
#define CLONE_THREAD         0x00010000
#define CLONE_NEWNS          0x00020000
#define CLONE_SYSVSEM        0x00040000
#define CLONE_SETTLS         0x00080000
#define CLONE_PARENT_SETTID  0x00100000
#define CLONE_CHILD_CLEARTID 0x00200000
#define CLONE_DETACHED       0x00400000
#define CLONE_UNTRACED       0x00800000
#define CLONE_CHILD_SETTID   0x01000000

/* membarrier() commands */
#define MEMBARRIER_CMD_QUERY                       0
#define MEMBARRIER_CMD_GLOBAL                      1
#define MEMBARRIER_CMD_PRIVATE_EXPEDITED           8
#define MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED  16

/* futex() operations; FUTEX_PRIVATE_FLAG / FUTEX_CLOCK_REALTIME may be or'ed in. */
#define FUTEX_WAIT           0
#define FUTEX_WAKE           1
#define FUTEX_REQUEUE        3
#define FUTEX_CMP_REQUEUE    4
#define FUTEX_WAKE_OP        5      /* *addr2 op= oparg; wake on addr, and on addr2 if old cmp cmparg */
#define FUTEX_WAIT_BITSET    9      /* absolute timeout; the bitset must not be 0 */
#define FUTEX_WAKE_BITSET    10
#define FUTEX_PRIVATE_FLAG   128
#define FUTEX_CLOCK_REALTIME 256
#define FUTEX_BITSET_MATCH_ANY 0xFFFFFFFF

/* FUTEX_WAKE_OP: val3 = op << 28 | cmp << 24 | oparg << 12 | cmparg (12-bit signed). */
#define FUTEX_OP_SET  0             /* *addr2 = oparg */
#define FUTEX_OP_ADD  1
#define FUTEX_OP_OR   2
#define FUTEX_OP_ANDN 3             /* &= ~oparg */
#define FUTEX_OP_XOR  4
#define FUTEX_OP_OPARG_SHIFT 8      /* or'ed into op: oparg is 1 << oparg */
#define FUTEX_OP_CMP_EQ 0
#define FUTEX_OP_CMP_NE 1
#define FUTEX_OP_CMP_LT 2
#define FUTEX_OP_CMP_LE 3
#define FUTEX_OP_CMP_GT 4
#define FUTEX_OP_CMP_GE 5

/*
 * Robust futexes (set_robust_list): a thread lists the mutexes it holds.
 * When it exits or execs, the kernel walks the list (and list_op_pending):
 * a futex word at entry + futex_offset whose owner (FUTEX_TID_MASK) is the
 * thread gets FUTEX_OWNER_DIED, keeps FUTEX_WAITERS, and one waiter is
 * woken. The list is circular: it ends where it comes back to the head.
 */
struct robust_list
{
    __abi_uptr next;            /* struct robust_list *; bit 0: a PI futex */
};

struct robust_list_head
{
    struct robust_list list;
    __abi_long futex_offset;
    __abi_uptr list_op_pending; /* struct robust_list * */
};

#define FUTEX_WAITERS    0x80000000
#define FUTEX_OWNER_DIED 0x40000000
#define FUTEX_TID_MASK   0x3FFFFFFF
#define ROBUST_LIST_LIMIT 2048

/*
 * Start of a program (Linux i386): esp points at argc, then argv[0..argc-1],
 * NULL, envp[...], NULL, then the auxiliary vector: (type, value) pairs of
 * 32-bit words ending with AT_NULL.
 */
#define AT_NULL     0
#define AT_PHDR     3       /* program headers in memory */
#define AT_PHENT    4       /* size of one */
#define AT_PHNUM    5       /* how many */
#define AT_PAGESZ   6
#define AT_BASE     7       /* interpreter base (0: none) */
#define AT_FLAGS    8
#define AT_ENTRY    9       /* the program's entry point */
#define AT_UID      11
#define AT_EUID     12
#define AT_GID      13
#define AT_EGID     14
#define AT_PLATFORM 15      /* "i686" */
#define AT_HWCAP    16      /* CPUID 1 edx */
#define AT_CLKTCK   17      /* times() ticks per second */
#define AT_SECURE   23
#define AT_RANDOM   25      /* 16 random bytes */
#define AT_EXECFN   31      /* the path given to execve */

/*
 * Signals (Linux i386 numbers). Each has a default action unless a handler
 * or SIG_IGN is set with rt_sigaction (below): SIGCHLD, SIGURG and SIGWINCH
 * are ignored, SIGSTOP, SIGTSTP, SIGTTIN and SIGTTOU stop the process until
 * SIGCONT, and the rest end it: the wait status says which signal
 * (WTERM_STATUS), the exit code is 128 + it. SIGKILL and SIGSTOP cannot be
 * caught, ignored or blocked. Only one of each standard signal (1~31) can
 * be pending; real-time signals (SIGRTMIN~SIGRTMAX, 32~64) queue, each with
 * its own siginfo, and come in order (lowest number first, then arrival).
 * Their default action ends the process.
 */
#define SIGHUP    1
#define SIGINT    2     /* Ctrl+C */
#define SIGQUIT   3     /* Ctrl+\ */
#define SIGILL    4
#define SIGTRAP   5
#define SIGABRT   6
#define SIGBUS    7
#define SIGFPE    8
#define SIGKILL   9
#define SIGUSR1   10
#define SIGSEGV   11
#define SIGUSR2   12
#define SIGPIPE   13
#define SIGALRM   14
#define SIGTERM   15
#define SIGSTKFLT 16
#define SIGCHLD   17
#define SIGCONT   18
#define SIGSTOP   19
#define SIGTSTP   20    /* Ctrl+Z */
#define SIGTTIN   21
#define SIGTTOU   22
#define SIGURG    23
#define SIGXCPU   24
#define SIGXFSZ   25
#define SIGVTALRM 26
#define SIGPROF   27
#define SIGWINCH  28
#define SIGIO     29
#define SIGPWR    30
#define SIGSYS    31
#define SIGRTMIN  32    /* the kernel's; musl keeps 32~34 for itself (SIGRTMIN() = 35) */
#define SIGRTMAX  64
#define NSIG      65    /* signals are 1 .. NSIG - 1 */

/*
 * rt_sigaction / rt_sigprocmask (174/175), the kernel side of sigaction()
 * and sigprocmask(). sigsetsize must be 8: 64 signal bits (bit n - 1 for
 * signal n).
 *
 * A caught signal is delivered on the way back to user mode: the kernel
 * pushes a Linux i386 signal frame on the user stack (struct sigcontext,
 * with SA_SIGINFO also siginfo_t and a ucontext) and calls the handler,
 * whose return address is sa_restorer (SA_RESTORER; libc's, calling
 * sigreturn / rt_sigreturn), or else a small trampoline in the frame. The
 * handler runs with sa_mask and the signal itself blocked (not with
 * SA_NODEFER) and a clean FPU; sigreturn puts back the registers, FPU and
 * mask. A system call cut short by a caught signal fails with EINTR, or
 * starts again with SA_RESTART (not sleeps, pause, poll, sigsuspend).
 *
 * fork copies handlers, mask and SIG_IGN; exec keeps the mask and SIG_IGN
 * and resets handlers to SIG_DFL. Pending signals survive exec, not fork.
 */
#define SIG_DFL ((__abi_sighandler)0)
#define SIG_IGN ((__abi_sighandler)1)

#define SIG_BLOCK   0
#define SIG_UNBLOCK 1
#define SIG_SETMASK 2

#define SA_NOCLDSTOP 0x00000001     /* SIGCHLD: not when a child stops */
#define SA_NOCLDWAIT 0x00000002     /* SIGCHLD: children are reaped by themselves */
#define SA_SIGINFO   0x00000004     /* handler(sig, siginfo_t *, ucontext *) */
#define SA_ONSTACK   0x08000000     /* run the handler on the sigaltstack */
#define SA_RESTART   0x10000000     /* restart interrupted system calls */
#define SA_NODEFER   0x40000000     /* do not block the signal in its handler */
#define SA_RESETHAND 0x80000000     /* back to SIG_DFL once delivered */
#define SA_RESTORER  0x04000000     /* restorer is the return address of the handler */

struct k_sigaction
{
    __abi_sighandler handler;
    __abi_ulong flags;              /* SA_* */
    __abi_sigrestorer restorer;
    unsigned int mask[2];
};

/* si_code values */
#define SI_USER     0       /* kill() */
#define SI_KERNEL   0x80    /* the kernel (Ctrl+C, alarm, a broken pipe) */
#define SI_QUEUE    (-1)    /* sigqueue() (rt_sigqueueinfo): si_value */
#define SI_TKILL    (-6)    /* tkill() / tgkill() (raise) */
#define CLD_EXITED  1       /* SIGCHLD: si_status = exit code */
#define CLD_KILLED  2       /*          si_status = the signal */
#define CLD_STOPPED 5
#define CLD_CONTINUED 6
#define SEGV_MAPERR 1       /* SIGSEGV: nothing mapped at si_addr */
#define SEGV_ACCERR 2       /*          not allowed there */
#define ILL_ILLOPN  2       /* SIGILL: illegal operand */
#define FPE_INTDIV  1       /* SIGFPE: integer division by zero */
#define FPE_FLTINV  7
#define BUS_ADRALN  1
#define BUS_ADRERR  2           /* a mapped page past the end of its file */
#define TRAP_BRKPT  1

/* What a SA_SIGINFO handler is told (Linux layout, 128 bytes). */
typedef struct
{
    int si_signo;
    int si_errno;
    int si_code;
    union
    {
        int _pad[sizeof(__abi_long) == 8 ? 28 : 29];     /* x86-64: the union starts at 16, not 12 */
        struct { int pid; unsigned int uid; } _kill;
        struct { int pid; unsigned int uid; union { int sival_int; __abi_uptr sival_ptr; } value; } _rt;
        struct { int pid; unsigned int uid; int status; __abi_long utime, stime; } _chld;
        struct { __abi_uptr addr; } _fault;
    } _sifields;
} siginfo_t;

#define si_pid    _sifields._kill.pid       /* sender (kill), the child (SIGCHLD) */
#define si_uid    _sifields._kill.uid
#define si_status _sifields._chld.status
#define si_addr   _sifields._fault.addr     /* SIGSEGV, SIGBUS, SIGILL, SIGFPE */
#define si_value  _sifields._rt.value       /* sigqueue() */

/*
 * The registers when the signal came, in the signal frame (Linux i386
 * or x86-64 struct sigcontext). sigreturn takes them back from here: a
 * handler may change them (eip, eax, ...); segment registers must stay
 * user ones.
 */
#if defined(__x86_64__) && !defined(__KERNEL__)
struct sigcontext
{
    unsigned long r8, r9, r10, r11, r12, r13, r14, r15;
    unsigned long rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp, rip, eflags;
    unsigned short cs, gs, fs, ss;
    unsigned long err, trapno, oldmask, cr2;
    unsigned long fpstate;  /* address of the saved FPU state (fxsave image), 0 = none */
    unsigned long reserved[8];
};
#else
struct sigcontext
{
    unsigned int gs, fs, es, ds;
    unsigned int edi, esi, ebp, esp, ebx, edx, ecx, eax;
    unsigned int trapno, err, eip, cs, eflags, esp_at_signal, ss;
    unsigned int fpstate;   /* user address of the saved FPU state (fxsave / fnsave image), 0 = none */
    unsigned int oldmask;   /* signals 1~32 blocked before the handler */
    unsigned int cr2;       /* faulting address (page fault) */
};
#endif

/*
 * sigaltstack(186): a stack for handlers set with SA_ONSTACK, per thread.
 * A handler starts at its top unless the thread is on it already. While
 * on it, it cannot be changed (EPERM). SS_AUTODISARM: a SA_SIGINFO handler
 * runs with it disabled, and rt_sigreturn brings it back (as Linux, a
 * handler without SA_SIGINFO leaves it alone).
 * Kept by fork, cleared by exec and in a new thread.
 */
typedef struct
{
    __abi_uptr ss_sp;
    int ss_flags;           /* SS_ONSTACK (read only), SS_DISABLE */
    __abi_ulong ss_size;
} stack_t;

#define SS_ONSTACK    1
#define SS_DISABLE    2
#define SS_AUTODISARM (1u << 31)
#define MINSIGSTKSZ   2048
#define SIGSTKSZ      8192

/* The third argument of a SA_SIGINFO handler (Linux struct ucontext). */
struct ucontext_k
{
    __abi_ulong uc_flags;
    __abi_uptr uc_link;     /* struct ucontext_k * */
    stack_t uc_stack;       /* the sigaltstack when the signal came; rt_sigreturn puts it back */
    struct sigcontext uc_mcontext;
    unsigned int uc_sigmask[2];     /* the mask before the handler (restored by rt_sigreturn) */
};

/* setitimer / getitimer (104/105): ITIMER_REAL only, sends SIGALRM. alarm() (27) sets it too. */
#define ITIMER_REAL    0
#define ITIMER_VIRTUAL 1
#define ITIMER_PROF    2

#define KSIGSET_SIZE 8

/* Exit code of a process ended by kill() (128 + SIGKILL, as in shells) */
#define EXIT_KILLED 137

/* Exit code of a process that wrote to a pipe nobody reads (128 + SIGPIPE) */
#define EXIT_PIPE 141

/*
 * exec() limits: entries in argv and in envp (each), and total bytes of
 * all argument and environment strings with their NULs (E2BIG beyond).
 */
#define EXEC_MAX_ARGS   1024
#define EXEC_MAX_ARGLEN (128 * 1024)

/* Longest path accepted by open/stat/exec/..., including the NUL */
#define PATH_MAX 128

/* reboot() */
#define REBOOT_RESTART  0
#define REBOOT_POWEROFF 1   /* ACPI S5 */

/* procinfo(): one process table slot */
struct procinfo
{
    unsigned int pid;
    unsigned int ppid;      /* 0 = no parent waiting for it */
    unsigned int pgid;      /* 0 for kernel threads */
    unsigned int user;      /* 1 = user process, 0 = kernel thread */
    char state[8];          /* "RUNNING", "READY", "SLEEP", "WAIT", "ZOMBIE", "STOPPED" */
    char name[16];
};

/* meminfo(): physical frames, kernel heap and block cache */
struct meminfo
{
    unsigned int page_size;
    unsigned int total_frames;
    unsigned int free_frames;
    unsigned int heap_mapped;   /* bytes */
    unsigned int heap_used;
    unsigned int heap_free;
    unsigned int cache_sectors;
    unsigned int cache_hits;
    unsigned int cache_misses;
    unsigned int cache_writes;
    unsigned int cache_bulk;
};

/* statfs(): usage of the file system holding a path */
struct statfs
{
    unsigned int f_bsize;       /* block size in bytes */
    unsigned int f_blocks;
    unsigned int f_bfree;
    unsigned int f_files;       /* inodes */
    unsigned int f_ffree;
    char f_type[8];             /* "rxfs", "devfs" */
};

/* Linux statfs64()/fstatfs64() (i386: packed, 84 bytes). */
struct linux_statfs64
{
    unsigned int f_type;        /* magic: RXFS_MAGIC_FS, PROC_SUPER_MAGIC ... */
    unsigned int f_bsize;
    unsigned long long f_blocks;
    unsigned long long f_bfree;
    unsigned long long f_bavail;
    unsigned long long f_files;
    unsigned long long f_ffree;
    int f_fsid[2];
    unsigned int f_namelen;
    unsigned int f_frsize;
    unsigned int f_flags;
    unsigned int f_spare[4];
} __attribute__((packed, aligned(4)));

#define RXFS_SUPER_MAGIC  0x52584653    /* "RXFS" */
#define PROC_SUPER_MAGIC  0x9fa0
#define DEVFS_SUPER_MAGIC 0x1373

/* pciinfo(): one PCI function found at boot */
struct pciinfo
{
    unsigned char bus, slot, func, header_type;
    unsigned short vendor_id, device_id;
    unsigned char class_code, subclass, prog_if, revision;
    unsigned char irq_line, irq_pin, pad[2];
    unsigned int bar[6];
    char class_name[32];
    char vendor_name[24];       /* "" if unknown */
};

/* netinfo(): one network interface */
#define NETIF_LOOPBACK 1            /* type */
#define NETIF_ETHERNET 2
#define NETIF_UP       0x1          /* flags: administratively on */
#define NETIF_RUNNING  0x2          /*        link is up */

struct netinfo
{
    char name[8];                   /* "lo", "eth0" */
    char driver[16];                /* "loopback", "e1000" */
    unsigned int type;
    unsigned int flags;
    unsigned char mac[6];
    unsigned short mtu;
    unsigned int speed;             /* Mb/s, 0 = down / unknown */
    unsigned int rx_packets, rx_bytes, rx_dropped, rx_errors;
    unsigned int tx_packets, tx_bytes, tx_dropped, tx_errors;
    unsigned char inet[4];          /* IPv4 address, 0.0.0.0 = none */
    unsigned char netmask[4];
    unsigned char gateway[4];
    unsigned int dhcp_lease;        /* seconds left on the DHCP lease, 0 = address not from DHCP */
};

/* netconfig(): what to change on an interface (fields not in `set` are kept) */
#define NETCONF_INET    0x01        /* address */
#define NETCONF_NETMASK 0x02        /* must be contiguous ones */
#define NETCONF_GATEWAY 0x04        /* 0.0.0.0 = none; else inside the subnet */
#define NETCONF_UP      0x08
#define NETCONF_DOWN    0x10
#define NETCONF_DHCP    0x20        /* (re)start DHCP; setting an address by hand stops it */

struct netconfig
{
    unsigned int set;               /* NETCONF_* */
    unsigned char inet[4];
    unsigned char netmask[4];
    unsigned char gateway[4];
};

/*
 * Sockets (BSD API, IPv4 only). int 0x80 passes three arguments, so, as
 * on Linux i386, every socket call goes through socketcall(op, args)
 * with its arguments in an array of 32-bit words. Addresses and ports in
 * struct sockaddr_in are in network byte order.
 */
#define SOCKOP_SOCKET       1   /* domain, type, protocol -> fd */
#define SOCKOP_BIND         2   /* fd, &addr, addrlen */
#define SOCKOP_CONNECT      3   /* fd, &addr, addrlen */
#define SOCKOP_LISTEN       4   /* fd, backlog */
#define SOCKOP_ACCEPT       5   /* fd, &addr (0 = don't care), &addrlen -> new fd */
#define SOCKOP_GETSOCKNAME  6   /* fd, &addr, &addrlen */
#define SOCKOP_GETPEERNAME  7   /* fd, &addr, &addrlen */
#define SOCKOP_SOCKETPAIR   8   /* AF_UNIX, SOCK_STREAM, 0, int fds[2] */
#define SOCKOP_SENDTO      11   /* fd, buf, len, flags, &addr (0 = connected), addrlen */
#define SOCKOP_RECVFROM    12   /* fd, buf, len, flags, &addr (0 = don't care), &addrlen */
#define SOCKOP_SHUTDOWN    13   /* fd, SHUT_* */
#define SOCKOP_SETSOCKOPT  14   /* fd, level, name, &value, len */
#define SOCKOP_GETSOCKOPT  15   /* fd, level, name, &value, &len */
#define SOCKOP_SENDMSG     16   /* fd, &msghdr, flags */
#define SOCKOP_RECVMSG     17   /* fd, &msghdr, flags */
#define SOCKOP_ACCEPT4     18   /* fd, &addr, &addrlen, SOCK_NONBLOCK|SOCK_CLOEXEC -> new fd */

#define AF_UNSPEC        0      /* getaddrinfo hints: any family (IPv4 is the only one) */
#define AF_UNIX          1      /* socketpair() only */
#define AF_INET          2
#define PF_INET          AF_INET

#define SOCK_STREAM      1      /* TCP */
#define SOCK_DGRAM       2      /* UDP */
#define SOCK_RAW         3      /* IPPROTO_ICMP only: whole ICMP datagrams (ping) */
#define SOCK_NONBLOCK    O_NONBLOCK  /* or-ed into socket()'s type: O_NONBLOCK from the start */
#define SOCK_CLOEXEC     0x80000     /* or-ed into socket()'s type: FD_CLOEXEC */

#define IPPROTO_IP       0
#define IPPROTO_ICMP     1
#define IPPROTO_TCP      6
#define IPPROTO_UDP      17

/* sendto/recvfrom flags */
#define MSG_PEEK         0x02   /* look at the next datagram without taking it */
#define MSG_TRUNC        0x20   /* recvmsg's msg_flags: the datagram was longer than the buffers */
#define MSG_DONTWAIT     0x40   /* fail with EAGAIN instead of blocking */

/* setsockopt/getsockopt */
#define SOL_SOCKET       1
#define SO_TYPE          3      /* get: SOCK_* */
#define SO_ERROR         4     /* get: pending error (e.g. ECONNREFUSED), then cleared */
#define SO_BROADCAST     6      /* int: allow sending to broadcast addresses */
#define SO_SNDBUF        7      /* get: send buffer size in bytes (TCP) */
#define SO_RCVBUF        8      /* get: receive queue limit in bytes */
#define SO_RCVTIMEO      20     /* struct timeval: recv gives up with EAGAIN after this */
#define SO_SNDTIMEO      21     /* accepted; sends never block yet */
#define IP_TTL           2      /* level IPPROTO_IP, int 1~255: TTL of what we send */
#define TCP_NODELAY      1      /* level IPPROTO_TCP, int: accepted; segments are never delayed */

/* shutdown(): which direction to close */
#define SHUT_RD          0      /* reads return end of file */
#define SHUT_WR          1      /* send FIN after the data already written */
#define SHUT_RDWR        2

#define INADDR_ANY       0x00000000u
#define INADDR_BROADCAST 0xFFFFFFFFu
#define INADDR_LOOPBACK  0x7F000001u    /* host byte order, as in <netinet/in.h> */

struct in_addr
{
    unsigned int s_addr;        /* network byte order */
};

struct sockaddr
{
    unsigned short sa_family;
    char sa_data[14];
};

struct sockaddr_in
{
    unsigned short sin_family;  /* AF_INET */
    unsigned short sin_port;    /* network byte order */
    struct in_addr sin_addr;
    unsigned char sin_zero[8];
};

/* arpinfo(): one slot of the ARP cache */
#define ARPINFO_INCOMPLETE 1        /* request sent, no answer yet */
#define ARPINFO_REACHABLE  2

struct arpinfo
{
    unsigned char ip[4];
    unsigned char mac[6];
    unsigned char state;            /* ARPINFO_* */
    unsigned char pad;
    char ifname[8];
    unsigned int expires;           /* seconds left (reachable) */
    unsigned int pending;           /* frames waiting for the answer */
};

/*
 * sockinfo(): one socket or TCP connection (netstat). TCP connections come
 * first, listeners and connections whose socket is closed included, then
 * the UDP and raw sockets.
 */
struct sockinfo
{
    unsigned int type;              /* SOCK_STREAM, SOCK_DGRAM, SOCK_RAW */
    unsigned int protocol;          /* IPPROTO_TCP, IPPROTO_UDP, IPPROTO_ICMP */
    unsigned char local_addr[4];    /* 0.0.0.0 = any */
    unsigned char remote_addr[4];   /* 0.0.0.0 = none */
    unsigned short local_port;      /* host byte order, 0 = not bound */
    unsigned short remote_port;     /* 0 = not connected */
    char state[12];                 /* TCP: "LISTEN", "ESTABLISHED", ...; others: "" */
    unsigned int recv_queued;       /* bytes received, not yet read */
    unsigned int send_queued;       /* TCP: bytes written, not yet acknowledged */
    unsigned int pid;               /* a process that has it open, 0 = none (kernel socket,
                                       or a closed TCP connection still finishing) */
};

/*
 * getkey() codes: printable ASCII and control codes as usual (Ctrl+letter
 * = 1~26, Enter '
', Backspace '', Tab '	', Esc 27), these above 0x7F.
 */
#define KEY_LEFT   0x81
#define KEY_RIGHT  0x82
#define KEY_UP     0x83
#define KEY_DOWN   0x84
#define KEY_HOME   0x85
#define KEY_END    0x86
#define KEY_DELETE 0x87
#define KEY_PGUP   0x88
#define KEY_PGDN   0x89
#define KEY_INSERT 0x8A

/* Ctrl+letter arrives as its control code: KEY_CTRL('C') == 3. */
#define KEY_CTRL(c) ((c) & 0x1F)

#endif
