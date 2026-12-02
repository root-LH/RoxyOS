#include "../include/net/net.h"
#include "../include/process.h"
#include "../include/scheduler.h"
#include "../include/wait.h"
#include "../include/cpu.h"
#include "../include/printk.h"

netdev_t *loopback_init(void);

#define NET_MAX_PROTOCOLS 8

typedef struct
{
    uint16_t ethertype;
    net_protocol_fn fn;
} protocol_t;

static protocol_t protocols[NET_MAX_PROTOCOLS];

static netbuf_queue_t rx_queue = NETBUF_QUEUE_INIT;
static wait_queue_t rx_wait = WAIT_QUEUE_INIT;

static uint32_t processed;
static uint32_t unknown;

void net_rx_enqueue(netbuf_t *nb)
{
    uint32_t flags = irq_save();

    if (rx_queue.count >= NET_RX_QUEUE_MAX)
    {
        nb->dev->stats.rx_dropped++;
        irq_restore(flags);

        netbuf_free(nb);
        return;
    }

    netbuf_enqueue(&rx_queue, nb);
    wait_queue_wake_all(&rx_wait);

    irq_restore(flags);
}

int net_register_protocol(uint16_t ethertype, net_protocol_fn fn)
{
    uint32_t flags = irq_save();
    int free_slot = -1;

    for (int i = 0; i < NET_MAX_PROTOCOLS; i++)
    {
        if (protocols[i].fn && protocols[i].ethertype == ethertype)
        {
            irq_restore(flags);
            return -1;
        }

        if (!protocols[i].fn && free_slot < 0)
            free_slot = i;
    }

    if (free_slot >= 0)
    {
        protocols[free_slot].ethertype = ethertype;
        protocols[free_slot].fn = fn;
    }

    irq_restore(flags);

    return free_slot >= 0 ? 0 : -1;
}

void net_unregister_protocol(uint16_t ethertype)
{
    uint32_t flags = irq_save();

    for (int i = 0; i < NET_MAX_PROTOCOLS; i++)
    {
        if (protocols[i].fn && protocols[i].ethertype == ethertype)
            protocols[i].fn = 0;
    }

    irq_restore(flags);
}

static net_protocol_fn find_protocol(uint16_t ethertype)
{
    uint32_t flags = irq_save();
    net_protocol_fn fn = 0;

    for (int i = 0; i < NET_MAX_PROTOCOLS && !fn; i++)
    {
        if (protocols[i].fn && protocols[i].ethertype == ethertype)
            fn = protocols[i].fn;
    }

    irq_restore(flags);

    return fn;
}

/* One received frame, in netd. */
static void net_input(netbuf_t *nb)
{
    netdev_t *dev = nb->dev;
    net_protocol_fn fn = 0;

    /*
     * Loopback frames carry their EtherType in nb->protocol. Ethernet
     * frames get their header parsed here once Ethernet (N2) exists;
     * until then nothing claims them.
     */
    if (dev->type == NETDEV_LOOPBACK)
        fn = find_protocol(nb->protocol);

    uint32_t flags = irq_save();
    processed++;

    if (!fn)
        unknown++;

    irq_restore(flags);

    if (!fn)
    {
        netbuf_free(nb);
        return;
    }

    fn(dev, nb);
}

static void netd_task(void)
{
    for (;;)
    {
        uint32_t flags = irq_save();

        while (rx_queue.count == 0)
            wait_queue_sleep(&rx_wait, 0);

        netbuf_t *nb = netbuf_dequeue(&rx_queue);

        irq_restore(flags);

        net_input(nb);
    }
}

void net_get_stats(net_stats_t *stats)
{
    uint32_t flags = irq_save();

    stats->queued = rx_queue.count;
    stats->processed = processed;
    stats->unknown = unknown;

    irq_restore(flags);
}

void net_init(void)
{
    loopback_init();

    process_t *netd = process_create_kernel(netd_task);

    if (!netd)
    {
        klog("[net] cannot start netd\n");
        return;
    }

    process_set_name(netd, "netd");
    scheduler_add(netd);
}
