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
#define SYS_LSEEK       19   /* lseek(fd, offset, whence) -> new offset        */
#define SYS_GETPID      20   /* getpid()                                       */
#define SYS_KILL        37   /* kill(pid, sig): pid < 0 = group -pid, 0 = own group */
#define SYS_RENAME      38   /* rename(old, new)                               */
#define SYS_MKDIR       39   /* mkdir(path, mode) (mode ignored)               */
#define SYS_RMDIR       40   /* rmdir(path): remove an empty directory         */
#define SYS_DUP         41   /* dup(fd) -> new fd                              */
#define SYS_PIPE        42   /* pipe(int fds[2]): fds[0] read, fds[1] write    */
#define SYS_BRK         45   /* brk(addr) -> the break after the call (addr if it moved) */
#define SYS_IOCTL       54   /* ioctl(fd, request, arg): TIOCGWINSZ only, else -ENOTTY */
#define SYS_FCNTL       55   /* fcntl(fd, F_*, arg)                            */
#define SYS_SETPGID     57   /* setpgid(pid, pgid): 0 = self / pgid = pid      */
#define SYS_DUP2        63   /* dup2(fd, newfd) -> newfd                       */
#define SYS_MUNMAP      91   /* munmap(addr, len)                              */
#define SYS_SOCKETCALL 102   /* socketcall(SOCKOP_*, args[]): the socket calls  */
#define SYS_STAT       106   /* stat(path, &st)                                */
#define SYS_FSTAT      108   /* fstat(fd, &st)                                 */
#define SYS_GETPGID    132   /* getpgid(pid) -> process group, 0 = self        */
#define SYS_READV      145   /* readv(fd, iov, iovcnt) -> bytes read           */
#define SYS_WRITEV     146   /* writev(fd, iov, iovcnt) -> bytes written       */
#define SYS_SCHED_YIELD 158  /* sched_yield()                                  */
#define SYS_POLL       168   /* poll(fds, nfds, timeout_ms) -> descriptors ready, 0 on timeout */
#define SYS_GETCWD     183   /* getcwd(buf, size) -> length with the NUL       */
#define SYS_MMAP2      192   /* mmap2(addr, len, prot, flags, fd, pgoff): anonymous only */
#define SYS_GETDENTS64 220   /* getdents64(fd, buf, size) -> bytes filled, 0 at the end */
#define SYS_SET_THREAD_AREA 243  /* set_thread_area(&user_desc): a TLS segment for %gs */
#define SYS_EXIT_GROUP 252   /* exit_group(code): = exit (one thread per process) */
#define SYS_SET_TID_ADDRESS 258  /* set_tid_address(&tid) -> tid (= pid)       */

/* Table size for the Linux numbers (the highest Linux i386 call is below this). */
#define SYSCALL_LINUX_COUNT 512

/* ---- RoxyOS-only calls ---- */
#define SYS_ROXY_BASE      0x1000
#define SYS_ROXY_GETKEY    (SYS_ROXY_BASE + 0)   /* getkey() -> raw key, no echo   */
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
