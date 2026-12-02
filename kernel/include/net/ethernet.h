#ifndef NET_ETHERNET_H
#define NET_ETHERNET_H

#include "../types.h"
#include "netdev.h"

#define ETH_ALEN    6
#define ETH_HLEN    14          /* destination, source, EtherType */

#define ETH_P_IPV4  0x0800
#define ETH_P_ARP   0x0806

extern const uint8_t eth_broadcast[ETH_ALEN];

/*
 * Sends payload nb (nb->data at the payload) to dst on dev with the given
 * EtherType: prepends the Ethernet header and transmits. On loopback no
 * header is added; the EtherType travels in nb->protocol. Always consumes
 * nb. Returns 0 or -1.
 */
int eth_send(netdev_t *dev, const uint8_t dst[ETH_ALEN], uint16_t ethertype, netbuf_t *nb);

/*
 * A received Ethernet frame (netd): checks the destination (ours or
 * broadcast), strips the header, sets nb->protocol and passes the payload
 * to the protocol registered for its EtherType. Consumes nb.
 */
void eth_input(netdev_t *dev, netbuf_t *nb);

typedef struct
{
    uint32_t not_for_us;        /* another host's unicast, or multicast */
    uint32_t too_short;
} eth_stats_t;

void eth_get_stats(eth_stats_t *stats);

#endif
