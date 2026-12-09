#ifndef DEVFS_H
#define DEVFS_H

#include "vfs.h"

/*
 * /dev: a fixed set of character devices, kept in memory.
 *   tty   keyboard in (a line at a time, echoed), screen + COM1 out
 *   null  reads end at once, writes are discarded
 *   zero  reads return zeros, writes are discarded
 *   random, urandom  random bytes (random.h); writes stir the pool
 */
fs_t *devfs_create(void);

/* 1 if inode is /dev/tty (the console). */
int devfs_is_tty(const inode_t *inode);

#endif
