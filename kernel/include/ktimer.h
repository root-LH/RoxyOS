#ifndef KTIMER_H
#define KTIMER_H

#include "types.h"

/*
 * One-shot kernel timer, counted in PIT ticks (PIT_HZ per second).
 *
 * The callback runs in the timer interrupt with interrupts disabled, so
 * it must be short and must not sleep: set a flag, wake a wait queue,
 * re-arm the timer. Work that can block belongs in a thread it wakes.
 *
 * A ktimer_t is owned by the caller (static or inside another object)
 * and must not be freed while it is pending: cancel it first.
 */
typedef struct ktimer
{
    struct ktimer *next;
    uint32_t expires;
    void (*fn)(void *arg);
    void *arg;
    int pending;
} ktimer_t;

void ktimer_init(ktimer_t *t, void (*fn)(void *arg), void *arg);

/* (Re)arms t to fire after `ticks` ticks (at least 1). */
void ktimer_start(ktimer_t *t, uint32_t ticks);

/* Stops t. Returns 1 if it was pending, 0 if it had fired or was never started. */
int ktimer_cancel(ktimer_t *t);

int ktimer_pending(const ktimer_t *t);

/* Fires every expired timer (timer IRQ). */
void ktimer_run(uint32_t now);

#endif
