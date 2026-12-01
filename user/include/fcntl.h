#ifndef _FCNTL_H
#define _FCNTL_H

#include "abi.h"    /* O_RDONLY, O_CREAT, ... */

/*
 * Returns a file descriptor, or -1. O_CREAT creates a missing file.
 * A third argument (the mode for O_CREAT) is accepted and ignored: the
 * file system has no permissions.
 */
int open(const char *path, int flags, ...);

#endif
