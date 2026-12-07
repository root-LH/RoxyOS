#include "../include/net/netbuf.h"
#include "../include/memory.h"
#include "../include/cpu.h"

/*
 * Freed buffers are kept for reuse, so steady traffic does not churn the
 * kernel heap with 2KB blocks.
 */
#define NETBUF_CACHE_MAX 64

static netbuf_t *free_list;
static netbuf_stats_t stats;

netbuf_t *netbuf_alloc(void)
{
    uint32_t flags = irq_save();
    netbuf_t *nb = 0;

    if (stats.in_use >= NETBUF_MAX)
    {
        stats.failed++;
        irq_restore(flags);
        return 0;
    }

    if (free_list)
    {
        nb = free_list;
        free_list = nb->next;
        stats.cached--;
    }
    else
    {
        nb = kmalloc(sizeof(netbuf_t));
    }

    if (!nb)
    {
        stats.failed++;
        irq_restore(flags);
        return 0;
    }

    if (++stats.in_use > stats.peak)
        stats.peak = stats.in_use;

    irq_restore(flags);

    nb->next = 0;
    nb->dev = 0;
    nb->protocol = 0;
    nb->port = 0;
    nb->addr = 0;
    nb->head = nb->buf;
    nb->size = NETBUF_SIZE;
    nb->ext = 0;
    nb->data = nb->buf + NETBUF_HEADROOM;
    nb->len = 0;

    return nb;
}

netbuf_t *netbuf_alloc_size(uint32_t payload)
{
    if (payload <= NETBUF_SIZE - NETBUF_HEADROOM)
        return netbuf_alloc();

    if (payload > NETBUF_LARGE_MAX - NETBUF_HEADROOM)
        return 0;

    uint8_t *ext = kmalloc(NETBUF_HEADROOM + payload);

    if (!ext)
        return 0;

    netbuf_t *nb = netbuf_alloc();

    if (!nb)
    {
        kfree(ext);
        return 0;
    }

    nb->ext = ext;
    nb->head = ext;
    nb->size = NETBUF_HEADROOM + payload;
    nb->data = ext + NETBUF_HEADROOM;

    return nb;
}

void netbuf_free(netbuf_t *nb)
{
    if (!nb)
        return;

    if (nb->ext)
    {
        kfree(nb->ext);
        nb->ext = 0;
    }

    uint32_t flags = irq_save();

    stats.in_use--;

    if (stats.cached < NETBUF_CACHE_MAX)
    {
        nb->next = free_list;
        free_list = nb;
        stats.cached++;
    }
    else
    {
        kfree(nb);
    }

    irq_restore(flags);
}

uint32_t netbuf_headroom(const netbuf_t *nb)
{
    return (uint32_t)(nb->data - nb->head);
}

uint32_t netbuf_tailroom(const netbuf_t *nb)
{
    return nb->size - netbuf_headroom(nb) - nb->len;
}

void *netbuf_push(netbuf_t *nb, uint32_t n)
{
    if (n > netbuf_headroom(nb))
        return 0;

    nb->data -= n;
    nb->len += n;

    return nb->data;
}

void *netbuf_pull(netbuf_t *nb, uint32_t n)
{
    if (n > nb->len)
        return 0;

    uint8_t *start = nb->data;

    nb->data += n;
    nb->len -= n;

    return start;
}

void *netbuf_put(netbuf_t *nb, uint32_t n)
{
    if (n > netbuf_tailroom(nb))
        return 0;

    uint8_t *end = nb->data + nb->len;

    nb->len += n;

    return end;
}

void netbuf_trim(netbuf_t *nb, uint32_t len)
{
    if (len < nb->len)
        nb->len = len;
}

void netbuf_get_stats(netbuf_stats_t *out)
{
    uint32_t flags = irq_save();
    *out = stats;
    irq_restore(flags);
}

void netbuf_enqueue(netbuf_queue_t *q, netbuf_t *nb)
{
    uint32_t flags = irq_save();

    nb->next = 0;

    if (q->tail)
        q->tail->next = nb;
    else
        q->head = nb;

    q->tail = nb;
    q->count++;

    irq_restore(flags);
}

netbuf_t *netbuf_dequeue(netbuf_queue_t *q)
{
    uint32_t flags = irq_save();
    netbuf_t *nb = q->head;

    if (nb)
    {
        q->head = nb->next;

        if (!q->head)
            q->tail = 0;

        q->count--;
        nb->next = 0;
    }

    irq_restore(flags);

    return nb;
}

void netbuf_queue_purge(netbuf_queue_t *q)
{
    netbuf_t *nb;

    while ((nb = netbuf_dequeue(q)) != 0)
        netbuf_free(nb);
}
