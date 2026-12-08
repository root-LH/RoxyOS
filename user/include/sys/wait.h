#ifndef _SYS_WAIT_H
#define _SYS_WAIT_H

#include <unistd.h>

/*
 * Waits for child pid (-1 = any) to exit and stores its exit code in
 * *status. Note: the status is the plain exit code, 128 + n for a process
 * ended by signal n (EXIT_KILLED for kill -9). Options: WNOHANG, and
 * WUNTRACED to also return a child that stopped (Ctrl+Z, SIGSTOP), with
 * *status = WSTOP_STATUS(sig): test it with WIFSTOPPED, which is only
 * meaningful with WUNTRACED (an exit code such as 0x147F looks the same).
 */
pid_t waitpid(pid_t pid, int *status, int options);

#define WIFSTOPPED(s) (((s) & 0xFF) == 0x7F && ((s) >> 8) > 0 && ((s) >> 8) < NSIG)
#define WSTOPSIG(s)   ((s) >> 8)

/* The signal that ended a process, or 0 if it exited normally (by its exit code). */
#define WTERMSIG_CODE(code) ((code) > 128 && (code) < 128 + NSIG ? (code) - 128 : 0)

/* waitpid(-1, status, 0) */
pid_t wait(int *status);

#endif
