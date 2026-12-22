#ifndef FUTEX_H
#define FUTEX_H

#include "types.h"
#include "paging.h"

/*
 * Futexes (Linux futex(2)): threads sleep on a 32-bit word of user
 * memory, named by (address space, address), or in shared memory by its
 * place in the shared object (vm_futex_key). Waiters hang on one of a
 * few hashed wait queues and are told apart by their key.
 */

/*
 * FUTEX_WAIT / FUTEX_WAIT_BITSET: sleeps while *addr == val, up to ticks
 * (0 = forever); only a wake whose bitset shares a bit with bitset wakes
 * it (FUTEX_WAIT: FUTEX_BITSET_MATCH_ANY). Returns 0 when woken, -EAGAIN
 * if *addr != val, -ETIMEDOUT, -EINTR, or -EFAULT for a bad address.
 */
int futex_wait(pte_t *pd, uaddr_t addr, uint32_t val, uint32_t ticks, uint32_t bitset);

/* FUTEX_WAKE: wakes up to n waiters on addr; returns how many. Safe from anywhere. */
int futex_wake(pte_t *pd, uaddr_t addr, int n);

/* FUTEX_WAKE_BITSET: the same, for waiters whose bitset meets bitset. */
int futex_wake_bitset(pte_t *pd, uaddr_t addr, int n, uint32_t bitset);

/*
 * FUTEX_WAKE_OP: atomically changes *addr2 as val3 says (abi.h), wakes up
 * to n waiters on addr, and up to n2 on addr2 if the old *addr2 compares
 * true. Returns how many woke; -EFAULT, -EINVAL, -ENOSYS (unknown op).
 */
int futex_wake_op(pte_t *pd, uaddr_t addr, int n, uaddr_t addr2, int n2, uint32_t val3);

/*
 * FUTEX_REQUEUE / FUTEX_CMP_REQUEUE: wakes up to n waiters on addr and
 * moves up to n2 of the rest to addr2. With check, fails with -EAGAIN
 * unless *addr == val. Returns the woken (+ moved, for CMP_REQUEUE) count.
 */
int futex_requeue(pte_t *pd, uaddr_t addr, int n, uaddr_t addr2, int n2,
                  int check, uint32_t val);

#endif
