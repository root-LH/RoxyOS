#ifndef _SYS_SELECT_H
#define _SYS_SELECT_H

#include <sys/time.h>   /* struct timeval */

/* Descriptor sets for select(). Descriptors only go up to 15, but sets are larger, as usual. */
#define FD_SETSIZE 64

typedef struct
{
    unsigned int fds_bits[FD_SETSIZE / 32];
} fd_set;

#define FD_ZERO(set)    do { for (int _i = 0; _i < FD_SETSIZE / 32; _i++) (set)->fds_bits[_i] = 0; } while (0)
#define FD_SET(fd, set)   ((set)->fds_bits[(fd) / 32] |= 1u << ((fd) % 32))
#define FD_CLR(fd, set)   ((set)->fds_bits[(fd) / 32] &= ~(1u << ((fd) % 32)))
#define FD_ISSET(fd, set) (((set)->fds_bits[(fd) / 32] >> ((fd) % 32)) & 1u)

/*
 * Waits until a descriptor in readfds can be read, one in writefds
 * written, or the timeout (NULL: no limit) passes; exceptfds never
 * becomes ready. Each set is cut down to the ready descriptors. Returns
 * how many there are (0 on timeout), or -1 (EBADF: a descriptor in a set
 * is not open; EINVAL; EINTR). Built on poll(); timeout is not updated.
 */
int select(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds,
           struct timeval *timeout);

#endif
