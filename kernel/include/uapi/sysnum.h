#ifndef ROXY_SYSNUM_H
#define ROXY_SYSNUM_H

/*
 * System call numbers, shared by the kernel, libc (user/lib/syscall.S)
 * and crt0. Only #defines: assembly includes this file too.
 *
 * The calls Linux also has use the Linux i386 numbers and meanings
 * (int 0x80, eax = number, ebx/ecx/edx/esi/edi = arguments, -errno on
 * failure), so a static Linux program calling them works unchanged.
 * Calls only RoxyOS has sit from SYS_ROXY_BASE up, where Linux has none.
 */

/* ---- Linux i386 numbers ---- */
#define SYS_EXIT         1   /* exit(code), does not return                    */
#define SYS_FORK         2   /* fork() -> child pid in parent, 0 in child      */
#define SYS_READ         3   /* read(fd, buf, len) -> bytes read, 0 at EOF     */
#define SYS_WRITE        4   /* write(fd, buf, len) -> bytes written           */
#define SYS_OPEN         5   /* open(path, flags, mode) -> fd (mode ignored)   */
#define SYS_CLOSE        6   /* close(fd)                                      */
#define SYS_WAITPID      7   /* waitpid(pid, &status, options) -> pid          */
#define SYS_UNLINK      10   /* unlink(path): remove a file                    */
#define SYS_EXECVE      11   /* execve(path, argv, envp), returns only on failure */
#define SYS_CHDIR       12   /* chdir(path)                                    */
#define SYS_TIME        13   /* time(&t or 0) -> seconds since 1970 (RTC, local time) */
#define SYS_CHMOD       15   /* chmod(path, mode): checks the path; permissions are fixed */
#define SYS_LCHOWN      16   /* lchown(path, uid, gid): the same (16-bit ids) */
#define SYS_LSEEK       19   /* lseek(fd, offset, whence) -> new offset        */
#define SYS_GETPID      20   /* getpid()                                       */
#define SYS_GETUID      24   /* getuid() -> 0: everything runs as root         */
#define SYS_ALARM       27   /* alarm(seconds) -> seconds left on the previous one (ITIMER_REAL) */
#define SYS_PAUSE       29   /* pause(): sleeps until a caught signal (-EINTR) or one that ends it */
#define SYS_ACCESS      33   /* access(path, mode): exists; X_OK needs a file or directory */
#define SYS_SYNC        36   /* sync(): writes what shared mappings changed    */
#define SYS_KILL        37   /* kill(pid, sig): pid < 0 = group -pid, 0 = own group */
#define SYS_RENAME      38   /* rename(old, new)                               */
#define SYS_MKDIR       39   /* mkdir(path, mode) (mode ignored)               */
#define SYS_RMDIR       40   /* rmdir(path): remove an empty directory         */
#define SYS_DUP         41   /* dup(fd) -> new fd                              */
#define SYS_PIPE        42   /* pipe(int fds[2]): fds[0] read, fds[1] write    */
#define SYS_BRK         45   /* brk(addr) -> the break after the call (addr if it moved) */
#define SYS_GETGID      47   /* getgid() -> 0                                  */
#define SYS_GETEUID     49   /* geteuid() -> 0                                 */
#define SYS_GETEGID     50   /* getegid() -> 0                                 */
#define SYS_IOCTL       54   /* ioctl(fd, request, arg): TIOCGWINSZ only, else -ENOTTY */
#define SYS_FCNTL       55   /* fcntl(fd, F_*, arg)                            */
#define SYS_SETPGID     57   /* setpgid(pid, pgid): 0 = self / pgid = pid      */
#define SYS_UMASK       60   /* umask(mask) -> the old mask (kept, no permissions to apply it to) */
#define SYS_DUP2        63   /* dup2(fd, newfd) -> newfd                       */
#define SYS_GETPPID     64   /* getppid() -> parent pid, 0 if none             */
#define SYS_GETPGRP     65   /* getpgrp() = getpgid(0)                         */
#define SYS_GETRUSAGE   77   /* getrusage(who, &rusage): zeros                 */
#define SYS_GETTIMEOFDAY 78  /* gettimeofday(&tv, &tz): tz is zeros            */
#define SYS_GETGROUPS   80   /* getgroups(size, list) -> 0: no supplementary groups */
#define SYS_READLINK    85   /* readlink(path, buf, size): /proc/self/exe; -EINVAL for the rest */
#define SYS_MUNMAP      91   /* munmap(addr, len)                              */
#define SYS_TRUNCATE    92   /* truncate(path, size)                           */
#define SYS_FTRUNCATE   93   /* ftruncate(fd, size)                            */
#define SYS_FCHMOD      94   /* fchmod(fd, mode): checks fd */
#define SYS_FCHOWN      95
#define SYS_SOCKETCALL 102   /* socketcall(SOCKOP_*, args[]): the socket calls  */
#define SYS_SETITIMER  104   /* setitimer(ITIMER_REAL, &new, &old)            */
#define SYS_GETITIMER  105   /* getitimer(ITIMER_REAL, &value)                */
#define SYS_STAT       106   /* stat(path, &st)                                */
#define SYS_FSTAT      108   /* fstat(fd, &st)                                 */
#define SYS_WAIT4      114   /* wait4(pid, &status, options, &rusage) -> pid (rusage zeros) */
#define SYS_SYSINFO    116   /* sysinfo(&info): uptime, memory, process count  */
#define SYS_SIGRETURN  119   /* sigreturn(): end of a handler without SA_SIGINFO (restorer) */
#define SYS_FSYNC      118   /* fsync(fd)                                      */
#define SYS_CLONE      120   /* clone(flags, stack, &ptid, &user_desc, &ctid)  */
#define SYS_UNAME      122   /* uname(&utsname)                                */
#define SYS_MPROTECT   125   /* mprotect(addr, len, prot)                      */
#define SYS_GETPGID    132   /* getpgid(pid) -> process group, 0 = self        */
#define SYS__LLSEEK    140   /* _llseek(fd, high, low, &result64, whence)      */
#define SYS__NEWSELECT 142   /* select(n, &r, &w, &e, &timeval)                */
#define SYS_MSYNC      144   /* msync(addr, len, MS_*)                         */
#define SYS_READV      145   /* readv(fd, iov, iovcnt) -> bytes read           */
#define SYS_WRITEV     146   /* writev(fd, iov, iovcnt) -> bytes written       */
#define SYS_FDATASYNC  148
#define SYS_SCHED_YIELD 158  /* sched_yield()                                  */
#define SYS_NANOSLEEP  162   /* nanosleep(&req, &rem): 32-bit timespec         */
#define SYS_MREMAP     163   /* mremap(addr, old_len, new_len, MREMAP_MAYMOVE) */
#define SYS_POLL       168   /* poll(fds, nfds, timeout_ms) -> descriptors ready, 0 on timeout */
#define SYS_PRCTL      172   /* prctl(PR_SET_NAME / PR_GET_NAME, name)         */
#define SYS_RT_SIGRETURN 173 /* rt_sigreturn(): end of a SA_SIGINFO handler    */
#define SYS_RT_SIGACTION 174 /* rt_sigaction(sig, &act, &oldact, 8): see abi.h  */
#define SYS_RT_SIGPROCMASK 175 /* rt_sigprocmask(how, &set, &old, 8)          */
#define SYS_RT_SIGPENDING 176  /* rt_sigpending(&set, 8): blocked signals waiting */
#define SYS_RT_SIGTIMEDWAIT 177 /* rt_sigtimedwait(&set, &info, &ts32, 8) -> the signal taken */
#define SYS_RT_SIGQUEUEINFO 178 /* rt_sigqueueinfo(tgid, sig, &info): sigqueue()    */
#define SYS_RT_SIGSUSPEND 179  /* rt_sigsuspend(&mask, 8): wait for a caught signal with mask set */
#define SYS_PREAD64    180   /* pread64(fd, buf, len, off_lo, off_hi): file offset unchanged */
#define SYS_PWRITE64   181   /* pwrite64(fd, buf, len, off_lo, off_hi)         */
#define SYS_CHOWN      182
#define SYS_GETCWD     183   /* getcwd(buf, size) -> length with the NUL       */
#define SYS_SIGALTSTACK 186   /* sigaltstack(&ss, &old): see abi.h               */
#define SYS_SENDFILE   187   /* sendfile(out, in, &off, count)                  */
#define SYS_VFORK      190   /* vfork(): fork() (copy-on-write), the parent waits for exec or exit */
#define SYS_UGETRLIMIT 191   /* getrlimit(resource, &limits)                   */
#define SYS_MMAP2      192   /* mmap2(addr, len, prot, flags, fd, pgoff)       */
#define SYS_TRUNCATE64 193   /* truncate64(path, size_lo, size_hi)              */
#define SYS_FTRUNCATE64 194
#define SYS_STAT64     195   /* stat64(path, &st64)                            */
#define SYS_LSTAT64    196   /* lstat64(path, &st64) = stat64 (no symbolic links) */
#define SYS_FSTAT64    197   /* fstat64(fd, &st64)                             */
#define SYS_LCHOWN32   198
#define SYS_GETUID32   199   /* the 32-bit id calls: all 0                     */
#define SYS_GETGID32   200
#define SYS_GETEUID32  201
#define SYS_GETEGID32  202
#define SYS_GETGROUPS32 205
#define SYS_FCHOWN32   207
#define SYS_CHOWN32    212
#define SYS_GETRESUID32 209
#define SYS_GETRESGID32 211
#define SYS_MADVISE    219   /* madvise(addr, len, MADV_*): DONTNEED frees, hints do nothing */
#define SYS_GETDENTS64 220   /* getdents64(fd, buf, size) -> bytes filled, 0 at the end */
#define SYS_FCNTL64    221   /* fcntl64 = fcntl                                */
#define SYS_GETTID     224   /* gettid() -> thread id (= getpid() in the first thread) */
#define SYS_GETXATTR   229   /* no extended attributes: -EOPNOTSUPP           */
#define SYS_LGETXATTR  230
#define SYS_FGETXATTR  231
#define SYS_LISTXATTR  232
#define SYS_LLISTXATTR 233
#define SYS_FLISTXATTR 234
#define SYS_TKILL      238   /* tkill(tid, sig): to that thread                */
#define SYS_SENDFILE64 239   /* sendfile64(out, in, &off64, count)              */
#define SYS_FUTEX      240   /* futex(addr, op, val, &ts32 | val2, addr2, val3) */
#define SYS_SCHED_GETAFFINITY 242 /* sched_getaffinity(pid, size, &mask): one CPU */
#define SYS_SET_THREAD_AREA 243  /* set_thread_area(&user_desc): a TLS segment for %gs */
#define SYS_GET_THREAD_AREA 244  /* get_thread_area(&user_desc): reads entry_number back */
#define SYS_FADVISE64  250   /* a hint: does nothing                          */
#define SYS_EXIT_GROUP 252   /* exit_group(code): every thread (exit ends only the caller) */
#define SYS_SET_TID_ADDRESS 258  /* set_tid_address(&tid) -> tid               */
#define SYS_CLOCK_GETTIME 265    /* clock_gettime(clock, &ts32)                */
#define SYS_CLOCK_GETRES  266    /* clock_getres(clock, &ts32): 1 ms           */
#define SYS_CLOCK_NANOSLEEP 267  /* clock_nanosleep(clock, flags, &req32, &rem32) */
#define SYS_STATFS64   268   /* statfs64(path, sizeof, &buf)                    */
#define SYS_FSTATFS64  269   /* fstatfs64(fd, sizeof, &buf)                     */
#define SYS_TGKILL     270   /* tgkill(tgid, tid, sig): to thread tid of tgid  */
#define SYS_UTIMES     271   /* utimes(path, tv[2]): only the mtime is kept     */
#define SYS_FADVISE64_64 272
#define SYS_WAITID     284   /* waitid(idtype, id, &siginfo, options, &rusage) */
#define SYS_OPENAT     295   /* openat(dirfd, path, flags, mode)               */
#define SYS_MKDIRAT    296
#define SYS_FCHOWNAT   298   /* fchownat(dirfd, path, uid, gid, flags) */
#define SYS_FUTIMESAT  299   /* futimesat(dirfd, path, tv[2])                   */
#define SYS_FSTATAT64  300   /* fstatat64(dirfd, path, &st64, flags)           */
#define SYS_UNLINKAT   301   /* unlinkat(dirfd, path, AT_REMOVEDIR)            */
#define SYS_RENAMEAT   302
#define SYS_READLINKAT 305   /* readlinkat(dirfd, path, buf, size)             */
#define SYS_FCHMODAT   306   /* fchmodat(dirfd, path, mode) */
#define SYS_FACCESSAT  307   /* faccessat(dirfd, path, mode, flags)            */
#define SYS_PSELECT6   308   /* pselect6(n, r, w, e, &ts32, { &mask, size })   */
#define SYS_PPOLL      309   /* ppoll(fds, nfds, &ts32, &mask, size)           */
#define SYS_SET_ROBUST_LIST 311  /* set_robust_list(head, len): walked when the thread exits or execs */
#define SYS_GET_ROBUST_LIST 312  /* get_robust_list(tid, &head, &len)              */
#define SYS_UTIMENSAT  320   /* utimensat(dirfd, path, ts[2], flags): mtime only */
#define SYS_DUP3       330   /* dup3(fd, newfd, O_CLOEXEC)                     */
#define SYS_PIPE2      331   /* pipe2(fds, O_CLOEXEC | O_NONBLOCK)             */
#define SYS_RT_TGSIGQUEUEINFO 335 /* rt_tgsigqueueinfo(tgid, tid, sig, &info)   */
#define SYS_PRLIMIT64  340   /* prlimit64(pid, resource, &new, &old): fixed limits */
#define SYS_RENAMEAT2  353   /* renameat2(..., RENAME_NOREPLACE)               */
#define SYS_GETRANDOM  355   /* getrandom(buf, len, flags): never blocks       */
#define SYS_SOCKET     359   /* the socketcall operations as calls of their own */
#define SYS_SOCKETPAIR 360
#define SYS_BIND       361
#define SYS_CONNECT    362
#define SYS_LISTEN     363
#define SYS_ACCEPT4    364   /* accept4(fd, &addr, &len, SOCK_NONBLOCK|SOCK_CLOEXEC) */
#define SYS_GETSOCKOPT 365
#define SYS_SETSOCKOPT 366
#define SYS_GETSOCKNAME 367
#define SYS_GETPEERNAME 368
#define SYS_SENDTO     369
#define SYS_SENDMSG    370
#define SYS_RECVFROM   371
#define SYS_RECVMSG    372
#define SYS_SHUTDOWN   373
#define SYS_MEMBARRIER 375   /* membarrier(cmd, 0): no-ops on one CPU          */
#define SYS_STATX      383   /* statx(dirfd, path, flags, mask, &statx)        */
#define SYS_CLOCK_GETTIME64 403  /* clock_gettime64(clock, &ts64)              */
#define SYS_CLOCK_GETRES_TIME64 406  /* clock_getres_time64(clock, &ts64)      */
#define SYS_CLOCK_NANOSLEEP_TIME64 407  /* clock_nanosleep_time64(clock, flags, &req64, &rem64) */
#define SYS_UTIMENSAT_TIME64 412  /* utimensat with 64-bit timespecs            */
#define SYS_PSELECT6_TIME64 413
#define SYS_PPOLL_TIME64 414
#define SYS_RT_SIGTIMEDWAIT_TIME64 421 /* rt_sigtimedwait with a 64-bit timespec */
#define SYS_FUTEX_TIME64 422  /* futex with a 64-bit timespec                  */
#define SYS_RSEQ       386   /* -ENOSYS, quietly: libcs do without            */
#define SYS_CLONE3     435
#define SYS_FACCESSAT2 439   /* faccessat with the flags argument              */

/* Table size for the Linux numbers (the highest Linux i386 call is below this). */
#define SYSCALL_LINUX_COUNT 512

/* ---- RoxyOS-only calls ---- */
#define SYS_ROXY_BASE      0x1000
/* SYS_ROXY_BASE + 0 was getkey(): libc reads /dev/tty in raw mode now. */
#define SYS_ROXY_SLEEP     (SYS_ROXY_BASE + 1)   /* sleep(milliseconds)            */
#define SYS_ROXY_UPTIME    (SYS_ROXY_BASE + 2)   /* uptime() -> milliseconds since boot */
#define SYS_ROXY_TCSETPGRP (SYS_ROXY_BASE + 3)   /* tcsetpgrp(pgid): group that gets Ctrl+C, 0 = none */
#define SYS_ROXY_TCGETPGRP (SYS_ROXY_BASE + 4)   /* tcgetpgrp() -> foreground group (0 = none) */
#define SYS_ROXY_PROCINFO  (SYS_ROXY_BASE + 5)   /* procinfo(slot, &info) -> 1, 0 if free */
#define SYS_ROXY_MEMINFO   (SYS_ROXY_BASE + 6)   /* meminfo(&info)                 */
#define SYS_ROXY_STATFS    (SYS_ROXY_BASE + 7)   /* statfs(path, &info) (struct statfs below, not Linux's) */
#define SYS_ROXY_PCIINFO   (SYS_ROXY_BASE + 8)   /* pciinfo(index, &info) -> 0, -ENODEV past the end */
#define SYS_ROXY_REBOOT    (SYS_ROXY_BASE + 9)   /* reboot(REBOOT_*), returns only on failure */
#define SYS_ROXY_ISATTY    (SYS_ROXY_BASE + 10)  /* isatty(fd) -> 1, or -ENOTTY / -EBADF */
#define SYS_ROXY_NETINFO   (SYS_ROXY_BASE + 11)  /* netinfo(index, &info) -> 0, -ENODEV past the end */
#define SYS_ROXY_ARPINFO   (SYS_ROXY_BASE + 12)  /* arpinfo(slot, &info) -> 1, 0 if free, -ENOENT past the end */
#define SYS_ROXY_NETCONFIG (SYS_ROXY_BASE + 13)  /* netconfig(ifname, &config): address, up/down */
#define SYS_ROXY_SOCKINFO  (SYS_ROXY_BASE + 14)  /* sockinfo(index, &info) -> 0, -ENOENT past the end */

#define SYSCALL_ROXY_COUNT 15

#endif
