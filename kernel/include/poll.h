#ifndef POLL_H
#define POLL_H

#include "types.h"

/*
 * poll() support. Processes in poll() sleep on one shared wait queue;
 * anything that can make a descriptor ready (data queued on a socket or
 * pipe, room freed, a connection accepted or closed, a key pressed) calls
 * poll_wake(), and every poller scans its descriptors again. With at most
 * MAX_PROCESS processes this is cheaper than per-object wait lists.
 *
 * A counter closes the gap between scanning and sleeping:
 *
 *     uint32_t seen = poll_generation();
 *     ... check every descriptor ...
 *     poll_sleep(seen, deadline);     returns at once if poll_wake ran since
 */

/* Something may have become ready. Any context, IRQ handlers included. */
void poll_wake(void);

uint32_t poll_generation(void);

/*
 * Sleeps until poll_wake() runs after `seen` was read, or until the
 * deadline (absolute ticks, 0 = none). Returns 0 when woken, -EAGAIN at
 * the deadline, -EINTR if the process was killed.
 */
int poll_sleep(uint32_t seen, uint32_t deadline);

#endif
