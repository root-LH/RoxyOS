#ifndef PROCFS_H
#define PROCFS_H

#include "vfs.h"

/*
 * /proc, the part programs such as busybox's ps, free and df read:
 *   /proc/meminfo, mounts, uptime, stat, loadavg
 *   /proc/<pid>/   one per process (group leader): stat, status,
 *                  cmdline, comm, exe, cwd, maps, fd/
 *   /proc/self     the caller's own <pid> directory
 * <pid>/exe, cwd and fd/N reach the file itself (the VFS has no symbolic
 * links; readlink() is answered by procfs_readlink): a pipe or socket in
 * fd/ is a placeholder that cannot be opened. The text of a file
 * is made each time it is read.
 */
fs_t *procfs_create(void);

/*
 * readlink() of a normalized absolute path: the link's target copied
 * into out (size bytes, no NUL needed). Returns its length, or -EINVAL
 * when abs is not a link.
 */
int procfs_readlink(const char *abs, char *out, uint32_t size);

#endif
