#ifndef PROCFS_H
#define PROCFS_H

#include "vfs.h"

/*
 * /proc, the little of it programs look for:
 *   /proc/self      the calling process
 *   /proc/self/exe  its program: opening or stat()ing it reaches the
 *                   program file itself (the VFS has no symbolic links;
 *                   readlink() is answered by procfs_readlink)
 */
fs_t *procfs_create(void);

/*
 * readlink() of a normalized absolute path: the link's target copied
 * into out (size bytes, no NUL needed). Returns its length, or -EINVAL
 * when abs is not a link.
 */
int procfs_readlink(const char *abs, char *out, uint32_t size);

#endif
