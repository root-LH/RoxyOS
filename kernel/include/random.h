#ifndef RANDOM_H
#define RANDOM_H

#include "types.h"

/*
 * Kernel random numbers (/dev/urandom, /dev/random, getrandom, AT_RANDOM):
 * ChaCha20 keyed from an entropy pool. The pool takes the TSC at every
 * device interrupt (keyboard, disk, network), the RTC time at boot and
 * whatever is written to /dev/random. Each request runs ChaCha20 with a
 * fresh TSC in the nonce and then replaces the key with more of its own
 * output, so earlier output cannot be recomputed from the state.
 *
 * There is no entropy estimate: /dev/random never blocks, as on Linux 5.6+.
 */

void random_init(void);

/* Mixes a value into the pool. Safe from IRQ handlers. */
void random_add(uint32_t value);

/* Fills buf with len random bytes. */
void random_get(void *buf, uint32_t len);

#endif
