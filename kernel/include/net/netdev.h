#ifndef NET_NETDEV_H
#define NET_NETDEV_H

#include "../types.h"
#include "netbuf.h"

#define NETDEV_MAX      8
#define NETDEV_NAME_MAX 8

/* netdev_t::type */
#define NETDEV_LOOPBACK 1
#define NETDEV_ETHERNET 2

/* netdev_t::flags */
#define NETDEV_UP       0x1     /* administratively on */
#define NETDEV_RUNNING  0x2     /* link is up */

typedef struct
{
    uint32_t rx_packets;
    uint32_t rx_bytes;
    uint32_t rx_dropped;        /* device down / receive queue full */
    uint32_t rx_errors;
    uint32_t tx_packets;
    uint32_t tx_bytes;
    uint32_t tx_dropped;        /* device down / too long */
    uint32_t tx_errors;         /* the driver refused it */
} netdev_stats_t;

/*
 * A network interface. A driver fills in a netdev_t it owns (name, type,
 * flags, mac, mtu, hard_header_len, transmit, priv) and calls
 * netdev_register.
 */
typedef struct netdev
{
    char name[NETDEV_NAME_MAX];
    int index;
    uint8_t type;
    uint32_t flags;
    uint8_t mac[6];
    uint16_t mtu;               /* largest payload above the link header */
    uint16_t hard_header_len;   /* link header bytes (14 for Ethernet) */
    uint32_t speed;             /* link speed in Mb/s, 0 = down / unknown */
    char driver[16];

    /* IPv4 configuration, host byte order (10.0.2.15 = 0x0A00020F); 0 = none. */
    uint32_t ipv4_addr;
    uint32_t ipv4_netmask;
    uint32_t ipv4_gateway;

    /*
     * Sends one frame (link header included) and takes ownership of nb,
     * also on failure. Returns 0, or -1. May be called from any thread
     * and with interrupts off, so it must not sleep.
     */
    int (*transmit)(struct netdev *dev, netbuf_t *nb);

    void *priv;
    netdev_stats_t stats;
} netdev_t;

/* Returns the new interface's index, or -1 if the table is full. */
int netdev_register(netdev_t *dev);

/* The next Ethernet name, "eth0", "eth1", ... (in the order drivers register them). */
void netdev_ethernet_name(char name[NETDEV_NAME_MAX]);

int netdev_count(void);
netdev_t *netdev_get(int index);
netdev_t *netdev_find(const char *name);

/* Builds a host-order IPv4 address: IPV4(10, 0, 2, 15). */
#define IPV4(a, b, c, d) \
    (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))

/*
 * Sets dev's IPv4 address, netmask and gateway (host order, 0 = none).
 * Forgets the ARP entries learned on dev and announces the new address.
 * Thread context.
 */
void netdev_set_ipv4(netdev_t *dev, uint32_t addr, uint32_t netmask, uint32_t gateway);

/* Turns dev on (announcing its address) or off (dropping its ARP entries). Thread context. */
void netdev_set_up(netdev_t *dev, int up);

/*
 * Sends nb through dev (nb->data starts with the link header). Always
 * consumes nb. Returns 0, or -1 if the device is down, the frame is too
 * long, or the driver failed.
 */
int netdev_transmit(netdev_t *dev, netbuf_t *nb);

/*
 * Called by a driver for each received frame, from any context (its IRQ
 * handler included). Consumes nb: it is queued for the network thread.
 */
void netdev_receive(netdev_t *dev, netbuf_t *nb);

#endif
