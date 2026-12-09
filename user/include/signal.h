#ifndef _SIGNAL_H
#define _SIGNAL_H

#include <unistd.h>     /* kill(), pid_t; SIG* come from abi.h */

/*
 * Signals have their default actions only (no handlers yet, see abi.h):
 * end the process (the wait status says by signal n; exit code 128 + n,
 * sys/wait.h WEXITCODE), stop it, continue it (SIGCONT)
 * or nothing (SIGCHLD, SIGURG, SIGWINCH).
 */

/* kill(getpid(), sig) */
int raise(int sig);

/* "Interrupt", "Stopped", ...; "Unknown signal" out of range. */
char *strsignal(int sig);

/* RoxyOS: the name without "SIG" ("INT", "TSTP"), or NULL out of range. */
const char *signal_name(int sig);

/* RoxyOS: the number of "INT", "SIGINT" or "2" (any case), or -1. */
int signal_number(const char *name);

#endif
