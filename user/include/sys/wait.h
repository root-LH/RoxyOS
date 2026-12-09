#ifndef _SYS_WAIT_H
#define _SYS_WAIT_H

#include <unistd.h>

/*
 * Waits for child pid (-1 = any, 0 = any in this process group, < -1 =
 * any in group -pid) to exit and stores its status in *status, encoded as
 * on Linux: take it apart with the macros below. Options: WNOHANG, and
 * WUNTRACED to also return a child that stopped (Ctrl+Z, SIGSTOP).
 */
pid_t waitpid(pid_t pid, int *status, int options);

/* The child called exit(): WEXITSTATUS is the code (0~255). */
#define WIFEXITED(s)   (((s) & 0x7F) == 0)
#define WEXITSTATUS(s) (((s) >> 8) & 0xFF)

/* A signal ended it: WTERMSIG is the signal. */
#define WIFSIGNALED(s) (((s) & 0x7F) != 0 && ((s) & 0x7F) != 0x7F)
#define WTERMSIG(s)    ((s) & 0x7F)

/* It stopped (WUNTRACED only): WSTOPSIG is the signal. */
#define WIFSTOPPED(s)  (((s) & 0xFF) == 0x7F)
#define WSTOPSIG(s)    WEXITSTATUS(s)

/* RoxyOS: the status as a shell's $? : the exit code, or 128 + the signal. */
#define WEXITCODE(s)   (WIFSIGNALED(s) ? 128 + WTERMSIG(s) : WEXITSTATUS(s))

/* waitpid(-1, status, 0) */
pid_t wait(int *status);

#endif
