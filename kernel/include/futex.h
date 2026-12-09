#ifndef FUTEX_H
#define FUTEX_H

#include "types.h"

/*
 * Futexes (Linux futex(2)): threads sleep on a 32-bit word of user
 * memory, named by (address space, address). Waiters hang on one of a
 * few hashed wait queues and are told apart by their key.
 */

/*
 * FUTEX_WAIT: sleeps while *addr == val, up to ticks (0 = forever).
 * Returns 0 when woken, -EAGAIN if *addr != val, -ETIMEDOUT, -EINTR, or
 * -EFAULT for a bad address.
 */
int futex_wait(uint32_t *pd, uint32_t addr, uint32_t val, uint32_t ticks);

/* FUTEX_WAKE: wakes up to n waiters on addr; returns how many. Safe from anywhere. */
int futex_wake(uint32_t *pd, uint32_t addr, int n);

/*
 * FUTEX_REQUEUE / FUTEX_CMP_REQUEUE: wakes up to n waiters on addr and
 * moves up to n2 of the rest to addr2. With check, fails with -EAGAIN
 * unless *addr == val. Returns the woken (+ moved, for CMP_REQUEUE) count.
 */
int futex_requeue(uint32_t *pd, uint32_t addr, int n, uint32_t addr2, int n2,
                  int check, uint32_t val);

#endif
