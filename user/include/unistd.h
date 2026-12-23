#ifndef _UNISTD_H
#define _UNISTD_H

#include <stddef.h>
#include "abi.h"    /* STDIN_FILENO, SEEK_*, ... (kernel/include/uapi) */

typedef int pid_t;
#ifndef _SSIZE_T_DEFINED
#define _SSIZE_T_DEFINED
typedef __PTRDIFF_TYPE__ ssize_t;    /* int on i386, long on x86-64 */
#endif
typedef __PTRDIFF_TYPE__ off_t;
typedef unsigned int uid_t;
typedef unsigned int gid_t;

/* System calls (user/lib/syscall.S). -1 means failure. */
ssize_t read(int fd, void *buf, size_t len);
ssize_t write(int fd, const void *buf, size_t len);
int close(int fd);

/* A copy of fd on the lowest free descriptor. */
int dup(int fd);

/* Makes newfd a copy of fd (closing newfd first). Returns newfd. */
int dup2(int fd, int newfd);

/* fds[0] reads what is written to fds[1]. */
int pipe(int fds[2]);
off_t lseek(int fd, off_t offset, int whence);

/* Returns the child's pid in the parent and 0 in the child. */
pid_t fork(void);

/*
 * Replaces this program with path. argv and envp ("NAME=value") are
 * NULL-terminated; argv NULL means { path, NULL }, envp NULL an empty
 * environment. Returns only on failure. Open descriptors stay open.
 * A bare name ("ls") not in the working directory is taken from /bin.
 */
int execve(const char *path, char *const argv[], char *const envp[]);

/* execve with the current environment. */
int exec(const char *path, char *const argv[]);
int execv(const char *path, char *const argv[]);

/* Like execv, but a name without '/' is searched in $PATH (DEFAULT_PATH if unset). */
int execvp(const char *file, char *const argv[]);

#define DEFAULT_PATH "/bin"

/* "NAME=value" strings, NULL-terminated (stdlib.h) */
extern char **environ;

/* 1 if fd is the console (/dev/tty), else 0 with errno ENOTTY or EBADF. */
int isatty(int fd);

/*
 * Whether path exists (F_OK). There are no permissions, so R_OK and W_OK
 * always pass; X_OK needs a regular file (or a directory). F_OK ... R_OK
 * come from abi.h.
 */
int access(const char *path, int mode);

pid_t getpid(void);

/*
 * The heap break (user/lib/malloc.c, on the brk system call). sbrk moves
 * it by increment bytes and returns the old break, or (void *)-1 with
 * errno ENOMEM. brk sets it to addr: 0, or -1 with errno ENOMEM.
 */
void *sbrk(__PTRDIFF_TYPE__ increment);
int brk(void *addr);

/*
 * Sends signal sig (SIG*, abi.h / <signal.h>) to process pid, to every
 * process of group -pid (pid < 0) or of the caller's group (pid 0). sig 0
 * only checks that the target exists.
 */
int kill(pid_t pid, int sig);

/*
 * Process groups. Ctrl+C (SIGINT), Ctrl+Z (SIGTSTP) and Ctrl+\ (SIGQUIT)
 * go to every process in the console's foreground group (while the
 * terminal has ISIG, see <termios.h>); with none (0) they arrive as input
 * instead. setpgid(0, 0) makes the caller lead a group of its own.
 * These two are RoxyOS's (no fd, 0 allowed); ioctl(fd, TIOCSPGRP) is the
 * Linux way.
 */
int setpgid(pid_t pid, pid_t pgid);
pid_t getpgid(pid_t pid);
int tcsetpgrp(pid_t pgid);
pid_t tcgetpgrp(void);

/* Lets the other ready processes run first. */
int sched_yield(void);

/* Milliseconds since boot. */
unsigned int uptime_ms(void);

/* Files and directories. Paths are relative to the working directory. */
int unlink(const char *path);
int rmdir(const char *path);
int rename(const char *old_path, const char *new_path);
int chdir(const char *path);

/*
 * Where path leads, in buf without a NUL; returns the length. Only the
 * entries of /proc (<pid>/exe, cwd, fd/N) are links here, EINVAL otherwise.
 */
ssize_t readlink(const char *path, char *buf, size_t size);

/* All 0: everything runs as root. */
uid_t getuid(void);
uid_t geteuid(void);
gid_t getgid(void);
gid_t getegid(void);

/* Copies the working directory into buf; returns buf, or NULL if it does not fit. */
char *getcwd(char *buf, size_t size);

/*
 * One key from the terminal (/dev/tty, even when stdin is a pipe), without
 * echo or line editing: ASCII (Enter '\n', Backspace '\b', Ctrl+C 3 ...), or
 * a KEY_* code (abi.h) for the escape sequences of arrows and the like.
 * -1 if a signal handler cut the wait short (EINTR) or there is no terminal.
 *
 * The first call switches the terminal to raw mode (termios: no ICANON,
 * ECHO, ISIG) and it stays so between calls, so keys typed meanwhile are
 * neither echoed nor held for a line. getkey_done() puts the settings back
 * as they were (exit() does too); call it before running other programs.
 */
int getkey(void);
void getkey_done(void);

/*
 * The next option letter of argv, one of those in options ("ab:c": b takes
 * an argument, left in optarg), or -1 at the first operand, argv[optind]
 * (options after operands are not looked for; "--" ends them). '?' for an
 * unknown letter (in optopt) or a missing argument (':' if options starts
 * with ':'), with a message unless opterr is 0 or options starts with ':'.
 */
int getopt(int argc, char *const argv[], const char *options);
extern char *optarg;
extern int optind, opterr, optopt;

void _exit(int code) __attribute__((noreturn));

/* Sleeps ms milliseconds (rounded up to the timer tick); -1 with EINTR if a handler runs. */
int sys_sleep(int ms);

/* Waits for a signal that runs a handler (then -1, EINTR) or ends the process. */
int pause(void);

/* SIGALRM after seconds (0 cancels); returns the seconds that were left on the old alarm. */
unsigned int alarm(unsigned int seconds);

/* user/lib/stdlib.c. A handler cuts these short: sleep returns the seconds left, msleep -1 (EINTR). */
unsigned int sleep(unsigned int seconds);
int msleep(unsigned int ms);

#endif
