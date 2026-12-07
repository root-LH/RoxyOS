#ifndef NET_DHCP_H
#define NET_DHCP_H

#include "../types.h"
#include "netdev.h"

/*
 * DHCP client (RFC 2131): one kernel thread "dhcp" per Ethernet interface
 * that uses it. DISCOVER -> OFFER -> REQUEST -> ACK, then the lease is
 * renewed at T1 (unicast to the server) and T2 (broadcast). The DNS
 * servers every interface is given go to /etc/resolv.conf together.
 *
 * If nobody answers and the first Ethernet interface has no address, it
 * falls back to QEMU user networking's fixed setup (10.0.2.15/24 via
 * 10.0.2.2, DNS 10.0.2.3) and stops; "ifconfig eth0 dhcp" tries again.
 * Other interfaces just stay as they are.
 */

#define DHCP_CLIENT_PORT 68
#define DHCP_SERVER_PORT 67
#define DHCP_DNS_MAX     3

/* dhcp_info_t::state */
#define DHCP_OFF         0      /* not running (never started, stopped, or address set by hand) */
#define DHCP_SELECTING   1      /* DISCOVER sent, waiting for offers */
#define DHCP_REQUESTING  2      /* REQUEST sent for an offer */
#define DHCP_BOUND       3
#define DHCP_RENEWING    4      /* past T1: asking the server again */
#define DHCP_REBINDING   5      /* past T2: asking any server */
#define DHCP_FALLBACK    6      /* no server answered: static address */

/* net_init calls it (the threads start with dhcp_start). */
void dhcp_init(void);

/*
 * Starts (or restarts) DHCP on dev; the address it has now is kept and
 * asked for until a server answers. Returns 0, or -EOPNOTSUPP if dev is
 * not Ethernet, -ENOMEM if its thread cannot be made.
 */
int dhcp_start(netdev_t *dev);

/* Stops DHCP on dev (if it runs there) and keeps its address: the user set one by hand. */
void dhcp_stop(netdev_t *dev);

/*
 * Renews the lease now instead of at T1 (kernel shell "net dhcp renew"):
 * on dev, or on every interface if dev is 0. -EINVAL if none is bound.
 */
int dhcp_renew(netdev_t *dev);

typedef struct
{
    int state;                      /* DHCP_* */
    char ifname[NETDEV_NAME_MAX];
    uint32_t addr;                  /* leased (host order) */
    uint32_t netmask;
    uint32_t router;
    uint32_t server;                /* the DHCP server that gave it */
    uint32_t dns[DHCP_DNS_MAX];
    uint32_t dns_count;
    uint32_t lease;                 /* seconds; 0xFFFFFFFF = forever */
    uint32_t lease_left;            /* seconds until it expires */
    uint32_t renew_left;            /* seconds until T1 (bound) */
} dhcp_info_t;

/* dev's client. Returns 0, or -1 if DHCP never ran on dev. */
int dhcp_get_info(const netdev_t *dev, dhcp_info_t *out);

/* Seconds left on dev's lease, 0 if dev's address is not from DHCP. */
uint32_t dhcp_lease_left(const netdev_t *dev);

const char *dhcp_state_name(int state);

typedef struct
{
    uint32_t discovers;
    uint32_t offers;
    uint32_t requests;
    uint32_t acks;
    uint32_t naks;
    uint32_t bad;                   /* not a reply to us, malformed */
} dhcp_stats_t;

void dhcp_get_stats(dhcp_stats_t *stats);

#endif
