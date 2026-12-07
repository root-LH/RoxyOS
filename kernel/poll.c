#include "include/poll.h"
#include "include/wait.h"
#include "include/cpu.h"
#include "include/pit.h"
#include "include/uapi/abi.h"

static wait_queue_t pollers = WAIT_QUEUE_INIT;
static volatile uint32_t generation;

void poll_wake(void)
{
    uint32_t flags = irq_save();

    generation++;
    wait_queue_wake_all(&pollers);

    irq_restore(flags);
}

uint32_t poll_generation(void)
{
    return generation;
}

int poll_sleep(uint32_t seen, uint32_t deadline)
{
    uint32_t flags = irq_save();
    int r = 0;

    /* Interrupts stay off from this check to the sleep: a wake-up in between is not lost. */
    if (generation == seen)
    {
        if (deadline)
        {
            int32_t left = (int32_t)(deadline - pit_get_ticks());

            r = left <= 0 ? WAIT_TIMEOUT
                          : wait_queue_sleep_timeout(&pollers, 1, (uint32_t)left);
        }
        else
        {
            r = wait_queue_sleep(&pollers, 1);
        }
    }

    irq_restore(flags);

    if (r < 0)
        return -EINTR;

    if (r == WAIT_TIMEOUT || (deadline && (int32_t)(pit_get_ticks() - deadline) >= 0))
        return generation == seen ? -EAGAIN : 0;

    return 0;
}
