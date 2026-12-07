#ifndef NET_IPV4_H
#define NET_IPV4_H

#include "../types.h"
#include "netdev.h"
#include "../uapi/abi.h"

/*
 * IPv4 (RFC 791), host only: no forwarding. Datagrams larger than the
 * MTU are sent in fragments (TCP never needs to: it sends with DF), and
 * fragments that arrive are put back together. Addresses are host-order
 * uint32_t, as in the rest of the kernel.
 */

#define IPV4_HLEN         20        /* header without options */
#define IPV4_DEFAULT_TTL  64

/* Largest payload of one datagram (65535 less a header without options). */
#define IPV4_MAX_PAYLOAD  (65535 - IPV4_HLEN)

/* Reassembly: datagrams at once, fragments of one, bytes held over all, time to finish. */
#define IPV4_REASS_MAX          8
#define IPV4_REASS_FRAGS_MAX    64
#define IPV4_REASS_BYTES_MAX    (256 * 1024)
#define IPV4_REASS_TIMEOUT_MS   30000

/* IPPROTO_ICMP / IPPROTO_TCP / IPPROTO_UDP come from the ABI (sockets use them too). */

#define IPV4_BROADCAST    0xFFFFFFFFu
#define IPV4_LOOPBACK_NET IPV4(127, 0, 0, 0)

/* What a protocol handler learns about the datagram it receives. */
typedef struct
{
    uint32_t src;
    uint32_t dst;
    uint8_t protocol;
    uint8_t ttl;
    uint8_t broadcast;              /* sent to a broadcast address */
    const uint8_t *header;          /* the IP header (before nb->data), for ICMP errors */
    uint32_t header_len;
} ipv4_meta_t;

/*
 * Handler for one IP protocol, run by netd with nb->data at the payload
 * (exactly the datagram's payload: link padding removed). Owns nb.
 */
typedef void (*ipv4_protocol_fn)(netdev_t *dev, netbuf_t *nb, const ipv4_meta_t *ip);

void ipv4_init(void);

/* Returns 0, or -1 if the protocol is taken or the table is full. */
int ipv4_register_protocol(uint8_t protocol, ipv4_protocol_fn fn);
void ipv4_unregister_protocol(uint8_t protocol);

/*
 * Picks the interface and next hop for dst: loopback for 127/8 and our
 * own addresses, the interface whose subnet holds dst, else the default
 * gateway. Returns 0, or -ENETUNREACH.
 */
int ipv4_route(uint32_t dst, netdev_t **dev, uint32_t *next_hop);

/*
 * Sends payload nb (nb->data at the payload) to dst: prepends the IP
 * header and hands it to ARP, in fragments if it is larger than the MTU
 * (TCP: DF, -EMSGSIZE instead). src 0 = the outgoing interface's
 * address, ttl 0 = IPV4_DEFAULT_TTL. Always consumes nb. Returns 0, or
 * -ENETUNREACH / -ENETDOWN / -EMSGSIZE / -ENOMEM.
 */
int ipv4_output(uint32_t src, uint32_t dst, uint8_t protocol, uint8_t ttl, netbuf_t *nb);

/*
 * Sends payload nb straight out of dev to dst, without routing: for the
 * DHCP client, which broadcasts from 0.0.0.0 before the interface has an
 * address. dst is normally 255.255.255.255 (no ARP); a unicast dst needs
 * dev to have an address. Always consumes nb. Returns 0 or -errno.
 */
int ipv4_output_dev(netdev_t *dev, uint32_t src, uint32_t dst, uint8_t protocol, netbuf_t *nb);

/* Is addr one of our interface addresses (or 127/8)? */
int ipv4_is_local(uint32_t addr);

/* 255.255.255.255, or the broadcast address of one of our subnets? */
int ipv4_is_broadcast(uint32_t addr);

/* The source address a datagram to dst gets (0 if there is no route). */
uint32_t ipv4_source_for(uint32_t dst);

/* Gives up on datagrams whose fragments did not all come in time. netd, every NET_TIMER_TICKS. */
void ipv4_timer(void);

typedef struct
{
    uint32_t received;
    uint32_t delivered;
    uint32_t bad_header;            /* version, lengths */
    uint32_t bad_checksum;
    uint32_t not_for_us;
    uint32_t fragments;             /* fragments received */
    uint32_t reassembled;           /* datagrams put back together */
    uint32_t reass_failed;          /* given up: timeout, too many, inconsistent */
    uint32_t unknown_protocol;
    uint32_t sent;
    uint32_t fragments_sent;
    uint32_t no_route;
    uint32_t too_big;
} ipv4_stats_t;

void ipv4_get_stats(ipv4_stats_t *stats);

#endif
