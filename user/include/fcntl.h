#ifndef _FCNTL_H
#define _FCNTL_H

#include "abi.h"    /* O_RDONLY, O_CREAT, ... */

/*
 * Returns a file descriptor, or -1. O_CREAT creates a missing file.
 * A third argument (the mode for O_CREAT) is accepted and ignored: the
 * file system has no permissions.
 */
int open(const char *path, int flags, ...);

/*
 * fcntl(fd, F_GETFL) / fcntl(fd, F_SETFL, flags): O_NONBLOCK and O_APPEND
 * of the open file (shared with its dup()s and fork()ed copies).
 * F_GETFD / F_SETFD: FD_CLOEXEC of this descriptor. F_DUPFD: a copy on
 * the lowest free descriptor >= arg. Returns -1 on failure.
 */
int fcntl(int fd, int cmd, ...);

#endif
