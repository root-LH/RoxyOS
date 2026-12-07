#ifndef NET_ARP_H
#define NET_ARP_H

#include "../types.h"
#include "netdev.h"

/*
 * ARP for IPv4 over Ethernet (RFC 826). IPv4 addresses are host-order
 * uint32_t here (10.0.2.2 = 0x0A000202), like everywhere in the kernel.
 */

#define ARP_CACHE_SIZE   32
#define ARP_PENDING_MAX  48         /* frames held per address being resolved (a 64 KB datagram in fragments) */
#define ARP_TTL_SECONDS  60         /* a reply is trusted this long */
#define ARP_RETRIES      3          /* requests before giving up (1 s apart) */

#define ARP_STATE_FREE        0
#define ARP_STATE_INCOMPLETE  1     /* request sent, waiting for the reply */
#define ARP_STATE_REACHABLE   2

/* Registers the ARP handler with netd. Called by net_init. */
void arp_init(void);

/*
 * Sends payload nb (EtherType ethertype) to next_hop on dev: right away
 * if its MAC is cached, otherwise after an ARP request is answered (the
 * frame waits, ARP_PENDING_MAX per address; it is dropped if nobody
 * answers). Thread context. Always consumes nb. Returns 0 if sent or
 * queued, -1 if dropped.
 */
int arp_output(netdev_t *dev, uint32_t next_hop, uint16_t ethertype, netbuf_t *nb);

/* Cached MAC of ip: 0 and fills mac if reachable, -1 otherwise. */
int arp_lookup(netdev_t *dev, uint32_t ip, uint8_t mac[6]);

/* Gratuitous ARP: announces dev's address (after it is set). */
void arp_announce(netdev_t *dev);

/* Ages entries and retries requests (netd, a few times per second). */
void arp_timer(void);

/* Forgets every entry of dev (0 = all); pending frames are dropped. */
void arp_flush(netdev_t *dev);

/* One cache slot, for netinfo-style listing. Returns 1 filled, 0 free, -1 past the end. */
typedef struct
{
    uint32_t ip;
    uint8_t mac[6];
    uint8_t state;
    char ifname[NETDEV_NAME_MAX];
    uint32_t seconds_left;          /* until it expires (reachable) */
    uint32_t pending;               /* frames waiting (incomplete) */
} arp_entry_info_t;

int arp_get_entry(int slot, arp_entry_info_t *out);

typedef struct
{
    uint32_t requests_sent;
    uint32_t replies_sent;
    uint32_t requests_received;
    uint32_t replies_received;
    uint32_t resolve_failed;        /* nobody answered ARP_RETRIES requests */
    uint32_t pending_dropped;       /* frames lost waiting for a reply */
    uint32_t bad;                   /* malformed / not IPv4-over-Ethernet */
    uint32_t conflicts;             /* someone else claims our address */
} arp_stats_t;

void arp_get_stats(arp_stats_t *stats);

#endif
