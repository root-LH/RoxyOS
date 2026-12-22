#include "include/futex.h"
#include "include/process.h"
#include "include/paging.h"
#include "include/vm.h"
#include "include/scheduler.h"
#include "include/cpu.h"
#include "include/wait.h"

#define FUTEX_BUCKETS 16

static wait_queue_t buckets[FUTEX_BUCKETS];

/* What waiters are told apart by (vm_futex_key). */
typedef struct
{
    const void *space;
    uaddr_t addr;
} futex_key_t;

static futex_key_t key_of(pte_t *pd, uaddr_t addr)
{
    futex_key_t key;

    vm_futex_key(pd, addr, &key.space, &key.addr);

    return key;
}

static wait_queue_t *bucket(futex_key_t key)
{
    uintptr_t h = (key.addr >> 2) ^ ((uintptr_t)key.space >> 5);

    return &buckets[(h ^ (h >> 7)) % FUTEX_BUCKETS];
}

static int read_word(pte_t *pd, uaddr_t addr, uint32_t *out)
{
    if (addr & 3)
        return -EINVAL;

    return copy_from_user(pd, out, addr, sizeof(*out)) == 0 ? 0 : -EFAULT;
}

int futex_wait(pte_t *pd, uaddr_t addr, uint32_t val, uint32_t ticks, uint32_t bitset)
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

    futex_key_t key = key_of(pd, addr);

    self->futex_space = key.space;
    self->futex_addr = key.addr;
    self->futex_bitset = bitset;

    int r = ticks ? wait_queue_sleep_timeout(bucket(key), 1, ticks)
                  : wait_queue_sleep(bucket(key), 1);

    self->futex_space = 0;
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
 * Wakes up to n waiters on (pd, addr) whose bitset meets bitset, then
 * (move) moves up to n2 more to addr2. Returns woken + moved. Interrupts off.
 */
static int wake_and_move(pte_t *pd, uaddr_t addr, int n, uaddr_t addr2, int n2, int move,
                         uint32_t bitset)
{
    futex_key_t from = key_of(pd, addr);
    wait_queue_t *wq = bucket(from);
    process_t *proc = wq->head;
    int woken = 0, moved = 0;

    while (proc && (woken < n || (move && moved < n2)))
    {
        process_t *next = proc->wait_next;

        if (proc->futex_space == from.space && proc->futex_addr == from.addr && (proc->futex_bitset & bitset))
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
                futex_key_t key = key_of(pd, addr2);
                wait_queue_t *to = bucket(key);

                proc->futex_space = key.space;
                proc->futex_addr = key.addr;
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

int futex_wake(pte_t *pd, uaddr_t addr, int n)
{
    return futex_wake_bitset(pd, addr, n, FUTEX_BITSET_MATCH_ANY);
}

int futex_wake_bitset(pte_t *pd, uaddr_t addr, int n, uint32_t bitset)
{
    if (addr & 3)
        return -EINVAL;

    uint32_t flags = irq_save();
    int woken = wake_and_move(pd, addr, n, 0, 0, 0, bitset);

    irq_restore(flags);

    return woken;
}

int futex_requeue(pte_t *pd, uaddr_t addr, int n, uaddr_t addr2, int n2,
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

    int r = wake_and_move(pd, addr, n, addr2, n2, 1, FUTEX_BITSET_MATCH_ANY);

    irq_restore(flags);

    return r;
}

/* A 12-bit field of FUTEX_WAKE_OP's val3, sign-extended. */
static int32_t op_field(uint32_t v)
{
    return (int32_t)(v << 20) >> 20;
}

int futex_wake_op(pte_t *pd, uaddr_t addr, int n, uaddr_t addr2, int n2, uint32_t val3)
{
    uint32_t op = (val3 >> 28) & 0xF, cmp = (val3 >> 24) & 0xF;
    int32_t oparg = op_field(val3 >> 12), cmparg = op_field(val3);

    if ((addr & 3) || (addr2 & 3))
        return -EINVAL;

    if (op & FUTEX_OP_OPARG_SHIFT)
    {
        if ((uint32_t)oparg > 31)
            return -EINVAL;

        oparg = (int32_t)(1u << oparg);
        op &= ~FUTEX_OP_OPARG_SHIFT;
    }

    if (op > FUTEX_OP_XOR || cmp > FUTEX_OP_CMP_GE)
        return -ENOSYS;

    /* One CPU, interrupts off: the read-modify-write of *addr2 is atomic. */
    uint32_t flags = irq_save();
    uint32_t old, now;
    int err = read_word(pd, addr2, &old);

    if (err == 0)
    {
        switch (op)
        {
            case FUTEX_OP_SET:  now = (uint32_t)oparg; break;
            case FUTEX_OP_ADD:  now = old + (uint32_t)oparg; break;
            case FUTEX_OP_OR:   now = old | (uint32_t)oparg; break;
            case FUTEX_OP_ANDN: now = old & ~(uint32_t)oparg; break;
            default:            now = old ^ (uint32_t)oparg; break;
        }

        if (copy_to_user(pd, addr2, &now, sizeof(now)) != 0)
            err = -EFAULT;
    }

    if (err != 0)
    {
        irq_restore(flags);
        return err;
    }

    int32_t o = (int32_t)old;
    int hit;

    switch (cmp)
    {
        case FUTEX_OP_CMP_EQ: hit = o == cmparg; break;
        case FUTEX_OP_CMP_NE: hit = o != cmparg; break;
        case FUTEX_OP_CMP_LT: hit = o < cmparg; break;
        case FUTEX_OP_CMP_LE: hit = o <= cmparg; break;
        case FUTEX_OP_CMP_GT: hit = o > cmparg; break;
        default:              hit = o >= cmparg; break;
    }

    int woken = wake_and_move(pd, addr, n, 0, 0, 0, FUTEX_BITSET_MATCH_ANY);

    if (hit)
        woken += wake_and_move(pd, addr2, n2, 0, 0, 0, FUTEX_BITSET_MATCH_ANY);

    irq_restore(flags);

    return woken;
}
