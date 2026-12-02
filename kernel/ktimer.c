#include "include/ktimer.h"
#include "include/cpu.h"
#include "include/pit.h"

/* Pending timers, soonest first. */
static ktimer_t *timers;

void ktimer_init(ktimer_t *t, void (*fn)(void *arg), void *arg)
{
    t->next = 0;
    t->expires = 0;
    t->fn = fn;
    t->arg = arg;
    t->pending = 0;
}

static void unlink_timer(ktimer_t *t)
{
    ktimer_t **link = &timers;

    while (*link && *link != t)
        link = &(*link)->next;

    if (*link)
        *link = t->next;

    t->next = 0;
    t->pending = 0;
}

void ktimer_start(ktimer_t *t, uint32_t ticks)
{
    uint32_t flags = irq_save();

    if (t->pending)
        unlink_timer(t);

    t->expires = pit_get_ticks() + (ticks ? ticks : 1);
    t->pending = 1;

    /* Tick counts wrap, so order by the signed distance. */
    ktimer_t **link = &timers;

    while (*link && (int32_t)((*link)->expires - t->expires) <= 0)
        link = &(*link)->next;

    t->next = *link;
    *link = t;

    irq_restore(flags);
}

int ktimer_cancel(ktimer_t *t)
{
    uint32_t flags = irq_save();
    int was_pending = t->pending;

    if (was_pending)
        unlink_timer(t);

    irq_restore(flags);

    return was_pending;
}

int ktimer_pending(const ktimer_t *t)
{
    return t->pending;
}

void ktimer_run(uint32_t now)
{
    while (timers && (int32_t)(now - timers->expires) >= 0)
    {
        ktimer_t *t = timers;

        timers = t->next;
        t->next = 0;
        t->pending = 0;

        /* The callback may re-arm t (or start others): the list is consistent here. */
        t->fn(t->arg);
    }
}
