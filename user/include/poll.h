#ifndef _POLL_H
#define _POLL_H

#include "abi.h"    /* struct pollfd, POLLIN, POLLOUT, ... */

typedef unsigned long nfds_t;

/*
 * Waits until one of fds[0..nfds) is ready for what its events ask
 * (POLLIN, POLLOUT), or timeout_ms passes (-1: no limit, 0: just look).
 * Fills in each revents (POLLERR, POLLHUP and POLLNVAL are always
 * reported) and returns how many entries have any, 0 on timeout, or -1
 * (EINVAL: more than POLL_MAX_FDS entries; EINTR).
 *
 * Ready means a read or write would not wait: data, end of file, a
 * connection to accept (POLLIN); room in a pipe or socket, a finished
 * non-blocking connect (POLLOUT). The console is readable once a key is
 * pressed; read() then waits for the whole line.
 */
int poll(struct pollfd *fds, nfds_t nfds, int timeout_ms);

#endif
