#include "include/futex.h"
#include "include/process.h"
#include "include/paging.h"
#include "include/scheduler.h"
#include "include/cpu.h"
#include "include/wait.h"

#define FUTEX_BUCKETS 16

static wait_queue_t buckets[FUTEX_BUCKETS];

static wait_queue_t *bucket(uint32_t *pd, uint32_t addr)
{
    uint32_t h = (addr >> 2) ^ ((uint32_t)pd >> 12);

    return &buckets[(h ^ (h >> 7)) % FUTEX_BUCKETS];
}

static int read_word(uint32_t *pd, uint32_t addr, uint32_t *out)
{
    if (addr & 3)
        return -EINVAL;

    return copy_from_user(pd, out, addr, sizeof(*out)) == 0 ? 0 : -EFAULT;
}

int futex_wait(uint32_t *pd, uint32_t addr, uint32_t val, uint32_t ticks)
{
    process_t *self = process_current();
    uint32_t cur;
    uint32_t flags = irq_save();
    int err = read_word(pd, addr, &cur);

    /* Checked with interrupts off: no wake can slip in before the sleep. */
    if (err == 0 && cur != val)
        err = -EAGAIN;

    if (err != 0)
    {
        irq_restore(flags);
        return err;
    }

    self->futex_pd = pd;
    self->futex_addr = addr;

    int r = ticks ? wait_queue_sleep_timeout(bucket(pd, addr), 1, ticks)
                  : wait_queue_sleep(bucket(pd, addr), 1);

    self->futex_pd = 0;
    self->futex_addr = 0;

    irq_restore(flags);

    return r < 0 ? -EINTR : r == WAIT_TIMEOUT ? -ETIMEDOUT : 0;
}

/* Takes proc off its queue: woken, or (to != 0) moved to another queue. */
static void unlink_waiter(wait_queue_t *wq, process_t *proc)
{
    process_t **link = &wq->head;

    while (*link && *link != proc)
        link = &(*link)->wait_next;

    if (*link)
        *link = proc->wait_next;

    proc->wait_next = 0;
    proc->waiting_on = 0;
}

/*
 * Wakes up to n waiters on (pd, addr), then moves up to n2 more to addr2
 * (to2 != 0). Returns woken + moved. Interrupts off.
 */
static int wake_and_move(uint32_t *pd, uint32_t addr, int n, uint32_t addr2, int n2, int move)
{
    wait_queue_t *wq = bucket(pd, addr);
    process_t *proc = wq->head;
    int woken = 0, moved = 0;

    while (proc && (woken < n || (move && moved < n2)))
    {
        process_t *next = proc->wait_next;

        if (proc->futex_pd == pd && proc->futex_addr == addr)
        {
            unlink_waiter(wq, proc);

            if (woken < n)
            {
                if (proc->state == PROCESS_WAITING)
                {
                    proc->state = PROCESS_READY;
                    scheduler_request_resched();
                }
                woken++;
            }
            else
            {
                wait_queue_t *to = bucket(pd, addr2);

                proc->futex_addr = addr2;
                proc->wait_next = to->head;
                to->head = proc;
                proc->waiting_on = to;
                moved++;
            }
        }

        proc = next;
    }

    return woken + moved;
}

int futex_wake(uint32_t *pd, uint32_t addr, int n)
{
    if (addr & 3)
        return -EINVAL;

    uint32_t flags = irq_save();
    int woken = wake_and_move(pd, addr, n, 0, 0, 0);

    irq_restore(flags);

    return woken;
}

int futex_requeue(uint32_t *pd, uint32_t addr, int n, uint32_t addr2, int n2,
                  int check, uint32_t val)
{
    if ((addr & 3) || (addr2 & 3))
        return -EINVAL;

    uint32_t flags = irq_save();

    if (check)
    {
        uint32_t cur;
        int err = read_word(pd, addr, &cur);

        if (err == 0 && cur != val)
            err = -EAGAIN;

        if (err != 0)
        {
            irq_restore(flags);
            return err;
        }
    }

    int r = wake_and_move(pd, addr, n, addr2, n2, 1);

    irq_restore(flags);

    return r;
}
