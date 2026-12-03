#ifndef NET_UDP_H
#define NET_UDP_H

#include "../types.h"
#include "netbuf.h"

/* UDP (RFC 768) for SOCK_DGRAM sockets. */

#define UDP_HLEN            8
#define UDP_EPHEMERAL_FIRST 49152   /* ports given to unbound sockets */
#define UDP_EPHEMERAL_LAST  65535

void udp_init(void);

/*
 * Prepends a UDP header (length and checksum over the pseudo header) to
 * payload nb; the caller sends it with ipv4_output. For the DHCP client,
 * which sends from 0.0.0.0 and so cannot use a socket.
 */
void udp_push_header(netbuf_t *nb, uint32_t src, uint16_t sport, uint32_t dst, uint16_t dport);

/*
 * An ICMP error about a datagram we sent (inner = the quoted IP header,
 * udp = the first 8 bytes of its payload): a connected socket it belongs
 * to gets ECONNREFUSED (port unreachable) or EHOSTUNREACH.
 */
void udp_icmp_error(const uint8_t *inner, const uint8_t *udp, uint8_t type, uint8_t code);

typedef struct
{
    uint32_t received;
    uint32_t delivered;
    uint32_t bad;                   /* short, bad length or checksum */
    uint32_t no_port;               /* nobody listening: port unreachable sent */
    uint32_t queue_full;            /* the socket's receive queue was full */
    uint32_t sent;
} udp_stats_t;

void udp_get_stats(udp_stats_t *stats);

#endif
