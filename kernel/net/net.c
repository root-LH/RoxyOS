#include "../include/net/net.h"
#include "../include/process.h"
#include "../include/scheduler.h"
#include "../include/wait.h"
#include "../include/cpu.h"
#include "../include/printk.h"
#include "../include/pit.h"
#include "../include/net/ethernet.h"
#include "../include/net/arp.h"
#include "../include/net/ipv4.h"
#include "../include/net/icmp.h"
#include "../include/net/udp.h"
#include "../include/net/dhcp.h"
#include "../include/net/tcp.h"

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

void net_deliver(netdev_t *dev, netbuf_t *nb)
{
    net_protocol_fn fn = find_protocol(nb->protocol);

    if (!fn)
    {
        uint32_t flags = irq_save();
        unknown++;
        irq_restore(flags);

        netbuf_free(nb);
        return;
    }

    fn(dev, nb);
}

/* One received frame, in netd. */
static void net_input(netbuf_t *nb)
{
    netdev_t *dev = nb->dev;

    uint32_t flags = irq_save();
    processed++;
    irq_restore(flags);

    /* Loopback frames have no link header: their EtherType is in nb->protocol. */
    if (dev->type == NETDEV_ETHERNET)
        eth_input(dev, nb);
    else
        net_deliver(dev, nb);
}

/* Housekeeping that netd runs every NET_TIMER_TICKS (ARP aging and retries, reassembly, TCP timers). */
static void net_timer(void)
{
    arp_timer();
    ipv4_timer();
    tcp_timer();
}

static void netd_task(void)
{
    uint32_t next_timer = pit_get_ticks() + NET_TIMER_TICKS;

    for (;;)
    {
        uint32_t flags = irq_save();

        for (;;)
        {
            int32_t left = (int32_t)(next_timer - pit_get_ticks());

            if (rx_queue.count != 0 || left <= 0)
                break;

            wait_queue_sleep_timeout(&rx_wait, 0, (uint32_t)left);
        }

        netbuf_t *nb = netbuf_dequeue(&rx_queue);

        irq_restore(flags);

        if (nb)
            net_input(nb);

        if ((int32_t)(pit_get_ticks() - next_timer) >= 0)
        {
            next_timer = pit_get_ticks() + NET_TIMER_TICKS;
            net_timer();
        }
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

void net_setup_interfaces(void)
{
    netdev_t *lo = netdev_find("lo");

    if (lo)
        netdev_set_ipv4(lo, IPV4(127, 0, 0, 1), IPV4(255, 0, 0, 0), 0);

    /*
     * Every Ethernet interface asks a DHCP server (QEMU's gives
     * 10.0.2.15/24); without one eth0 falls back to that.
     */
    for (int i = 0; i < netdev_count(); i++)
    {
        netdev_t *dev = netdev_get(i);

        if (dev->type == NETDEV_ETHERNET)
            dhcp_start(dev);
    }
}

void net_init(void)
{
    loopback_init();
    arp_init();
    ipv4_init();
    icmp_init();
    udp_init();
    tcp_init();
    dhcp_init();

    process_t *netd = process_create_kernel(netd_task);

    if (!netd)
    {
        klog("[net] cannot start netd\n");
        return;
    }

    process_set_name(netd, "netd");
    scheduler_add(netd);
}
