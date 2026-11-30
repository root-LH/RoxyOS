#ifndef _ERRNO_H
#define _ERRNO_H

#include "abi.h"    /* EPERM, ENOENT, ... (shared with the kernel) */

/*
 * Set by a failing system call wrapper (and some library functions) to
 * one of the E* codes; never cleared by a successful call.
 */
extern int errno;

#endif
