#ifndef _SYS_STAT_H
#define _SYS_STAT_H

#include "abi.h"    /* struct stat, S_IF*, S_IS* */

typedef unsigned int mode_t;

int stat(const char *path, struct stat *st);

/* Does not follow a symbolic link. RoxyOS has none, so there it is stat. */
int lstat(const char *path, struct stat *st);
int fstat(int fd, struct stat *st);

/* mode is accepted and ignored: the file system has no permissions. */
int mkdir(const char *path, mode_t mode);

#endif
