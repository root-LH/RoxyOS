#ifndef NET_NET_H
#define NET_NET_H

#include "../types.h"
#include "netdev.h"

/*
 * Receive path: a driver's IRQ handler hands frames to netdev_receive,
 * which only queues them. The kernel thread "netd" takes them off the
 * queue and runs the protocol code, so protocols may take mutexes and
 * allocate, and never run in interrupt context.
 */

/* Frames waiting for netd; more are dropped (the device's rx_dropped). */
#define NET_RX_QUEUE_MAX 256

/* Registers the loopback interface and ARP, starts netd. After scheduler_init. */
void net_init(void);

/* Gives lo 127.0.0.1/8 and eth0 (if any) QEMU's 10.0.2.15/24 via 10.0.2.2. After the drivers. */
void net_setup_interfaces(void);

/* netd runs its housekeeping (ARP aging and retries) this often. */
#define NET_TIMER_TICKS (PIT_HZ / 10)       /* 100 ms */

/* Passes nb (payload, nb->protocol set) to the handler for its EtherType. netd only. */
void net_deliver(netdev_t *dev, netbuf_t *nb);

/* Queues nb (nb->dev set) for netd. Any context. */
void net_rx_enqueue(netbuf_t *nb);

/*
 * Handler for one EtherType, run by netd with nb->data at the payload
 * (link header already removed). The handler owns nb and must free it.
 */
typedef void (*net_protocol_fn)(netdev_t *dev, netbuf_t *nb);

/* Returns 0, or -1 if the EtherType is taken or the table is full. */
int net_register_protocol(uint16_t ethertype, net_protocol_fn fn);
void net_unregister_protocol(uint16_t ethertype);

typedef struct
{
    uint32_t queued;            /* frames waiting for netd now */
    uint32_t processed;         /* frames netd has handled */
    uint32_t unknown;           /* nothing handles their EtherType / link type */
} net_stats_t;

void net_get_stats(net_stats_t *stats);

/* EtherType 0x88B5, IEEE "local experimental": used by the self test. */
#define ETH_P_LOCAL_EXP 0x88B5

/* Kernel shell "net test": checks the N0 building blocks. Returns the failure count. */
int net_selftest(void);

#endif
