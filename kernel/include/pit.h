#ifndef PIT_H
#define PIT_H

#include "types.h"

/* Timer interrupts per second (tick rate): one tick per millisecond. */
#define PIT_HZ 1000

_Static_assert(1000 % PIT_HZ == 0, "a tick must be a whole number of milliseconds");

void pit_init(uint32_t frequency);
uint32_t pit_get_ticks(void);
extern volatile uint32_t timer_ticks;

/* IRQ0: counts a tick and advances the clocks below. */
void pit_tick(void);

/*
 * Time since boot. Not ticks * (1000 / PIT_HZ): the PIT's 1193182 Hz does
 * not divide evenly (1000 Hz is really 1000.15 Hz), so these count the
 * real elapsed time and do not drift. Milliseconds wrap after 49.7 days.
 */
uint32_t pit_uptime_ms(void);
uint32_t pit_uptime_seconds(void);

/* Whole seconds since boot and the milliseconds past them (0~999), read together. */
void pit_uptime_split(uint32_t *seconds, uint32_t *millis);

/* Milliseconds -> ticks, rounded up (so a short nonzero wait is not 0). */
static inline uint32_t ms_to_ticks(uint32_t ms)
{
    return ms / (1000 / PIT_HZ) + (ms % (1000 / PIT_HZ) != 0);
}

static inline uint32_t ticks_to_ms(uint32_t ticks)
{
    return ticks * (1000 / PIT_HZ);
}

#endif
