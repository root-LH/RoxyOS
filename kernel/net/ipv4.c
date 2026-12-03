#include "../include/net/ipv4.h"
#include "../include/net/icmp.h"
#include "../include/net/arp.h"
#include "../include/net/ethernet.h"
#include "../include/net/net.h"
#include "../include/net/byteorder.h"
#include "../include/net/checksum.h"
#include "../include/uapi/abi.h"
#include "../include/cpu.h"
#include "../include/string.h"

#define IPV4_MAX_PROTOCOLS 8

#define IP_FLAG_DF   0x4000
#define IP_FLAG_MF   0x2000
#define IP_OFFSET    0x1FFF

typedef struct
{
    uint8_t protocol;
    ipv4_protocol_fn fn;
} ip_protocol_t;

static ip_protocol_t protocols[IPV4_MAX_PROTOCOLS];
static ipv4_stats_t stats;
static uint16_t next_id;

static void count(uint32_t *counter)
{
    uint32_t flags = irq_save();
    (*counter)++;
    irq_restore(flags);
}

int ipv4_register_protocol(uint8_t protocol, ipv4_protocol_fn fn)
{
    uint32_t flags = irq_save();
    int slot = -1;

    for (int i = 0; i < IPV4_MAX_PROTOCOLS; i++)
    {
        if (protocols[i].fn && protocols[i].protocol == protocol)
        {
            irq_restore(flags);
            return -1;
        }

        if (!protocols[i].fn && slot < 0)
            slot = i;
    }

    if (slot >= 0)
    {
        protocols[slot].protocol = protocol;
        protocols[slot].fn = fn;
    }

    irq_restore(flags);

    return slot >= 0 ? 0 : -1;
}

void ipv4_unregister_protocol(uint8_t protocol)
{
    uint32_t flags = irq_save();

    for (int i = 0; i < IPV4_MAX_PROTOCOLS; i++)
    {
        if (protocols[i].fn && protocols[i].protocol == protocol)
            protocols[i].fn = 0;
    }

    irq_restore(flags);
}

static ipv4_protocol_fn find_protocol(uint8_t protocol)
{
    uint32_t flags = irq_save();
    ipv4_protocol_fn fn = 0;

    for (int i = 0; i < IPV4_MAX_PROTOCOLS && !fn; i++)
    {
        if (protocols[i].fn && protocols[i].protocol == protocol)
            fn = protocols[i].fn;
    }

    irq_restore(flags);

    return fn;
}

static int is_loopback_addr(uint32_t addr)
{
    return (addr >> 24) == 127;
}

int ipv4_is_local(uint32_t addr)
{
    if (is_loopback_addr(addr))
        return 1;

    for (int i = 0; i < netdev_count(); i++)
    {
        netdev_t *d = netdev_get(i);

        if (d->ipv4_addr && d->ipv4_addr == addr)
            return 1;
    }

    return 0;
}

int ipv4_is_broadcast(uint32_t addr)
{
    if (addr == IPV4_BROADCAST)
        return 1;

    for (int i = 0; i < netdev_count(); i++)
    {
        netdev_t *d = netdev_get(i);

        if (d->ipv4_addr && d->ipv4_netmask && d->ipv4_netmask != 0xFFFFFFFF &&
            addr == (d->ipv4_addr | ~d->ipv4_netmask))
            return 1;
    }

    return 0;
}

uint32_t ipv4_source_for(uint32_t dst)
{
    netdev_t *dev;
    uint32_t hop;

    if (ipv4_route(dst, &dev, &hop) != 0)
        return 0;

    return ipv4_is_local(dst) ? dst : dev->ipv4_addr;
}

static netdev_t *loopback_dev(void)
{
    for (int i = 0; i < netdev_count(); i++)
    {
        if (netdev_get(i)->type == NETDEV_LOOPBACK)
            return netdev_get(i);
    }

    return 0;
}

static int usable(const netdev_t *d)
{
    return (d->flags & NETDEV_UP) && d->ipv4_addr;
}

int ipv4_route(uint32_t dst, netdev_t **dev, uint32_t *next_hop)
{
    /* Our own addresses go through loopback. */
    if (ipv4_is_local(dst))
    {
        netdev_t *lo = loopback_dev();

        if (!lo || !(lo->flags & NETDEV_UP))
            return -ENETUNREACH;

        *dev = lo;
        *next_hop = dst;
        return 0;
    }

    netdev_t *first_ethernet = 0;

    /* On a directly connected subnet (or its broadcast address). */
    for (int i = 0; i < netdev_count(); i++)
    {
        netdev_t *d = netdev_get(i);

        if (!usable(d) || d->type != NETDEV_ETHERNET)
            continue;

        if (!first_ethernet)
            first_ethernet = d;

        if ((dst & d->ipv4_netmask) == (d->ipv4_addr & d->ipv4_netmask))
        {
            *dev = d;
            *next_hop = dst;
            return 0;
        }
    }

    if (dst == IPV4_BROADCAST && first_ethernet)
    {
        *dev = first_ethernet;
        *next_hop = dst;
        return 0;
    }

    /* Default route: the first interface with a gateway. */
    for (int i = 0; i < netdev_count(); i++)
    {
        netdev_t *d = netdev_get(i);

        if (usable(d) && d->ipv4_gateway)
        {
            *dev = d;
            *next_hop = d->ipv4_gateway;
            return 0;
        }
    }

    return -ENETUNREACH;
}

/* Prepends the IP header and sends nb through dev to next_hop. Consumes nb. */
static int send_via(netdev_t *dev, uint32_t next_hop, uint32_t src, uint32_t dst,
                    uint8_t protocol, uint8_t ttl, netbuf_t *nb)
{
    if (!(dev->flags & NETDEV_UP))
    {
        netbuf_free(nb);
        return -ENETDOWN;
    }

    if (nb->len + IPV4_HLEN > dev->mtu)
    {
        count(&stats.too_big);
        netbuf_free(nb);
        return -EMSGSIZE;
    }

    uint8_t *h = netbuf_push(nb, IPV4_HLEN);

    if (!h)
    {
        netbuf_free(nb);
        return -ENOMEM;
    }

    uint32_t flags = irq_save();
    uint16_t id = next_id++;
    stats.sent++;
    irq_restore(flags);

    h[0] = 0x45;                        /* version 4, 5 words */
    h[1] = 0;                           /* TOS */
    put_be16(h + 2, (uint16_t)nb->len);
    put_be16(h + 4, id);
    put_be16(h + 6, IP_FLAG_DF);
    h[8] = ttl ? ttl : IPV4_DEFAULT_TTL;
    h[9] = protocol;
    put_be16(h + 10, 0);
    put_be32(h + 12, src);
    put_be32(h + 16, dst);
    put_be16(h + 10, inet_checksum(h, IPV4_HLEN));

    return arp_output(dev, next_hop, ETH_P_IPV4, nb) == 0 ? 0 : -EHOSTUNREACH;
}

int ipv4_output(uint32_t src, uint32_t dst, uint8_t protocol, uint8_t ttl, netbuf_t *nb)
{
    netdev_t *dev;
    uint32_t next_hop;
    int err = ipv4_route(dst, &dev, &next_hop);

    if (err)
    {
        count(&stats.no_route);
        netbuf_free(nb);
        return err;
    }

    /* To ourselves, the source is the address we are talking to. */
    if (!src)
        src = ipv4_is_local(dst) ? dst : dev->ipv4_addr;

    return send_via(dev, next_hop, src, dst, protocol, ttl, nb);
}

int ipv4_output_dev(netdev_t *dev, uint32_t src, uint32_t dst, uint8_t protocol, netbuf_t *nb)
{
    return send_via(dev, dst, src, dst, protocol, 0, nb);
}

static void ipv4_input(netdev_t *dev, netbuf_t *nb)
{
    const uint8_t *h = nb->data;

    count(&stats.received);

    if (nb->len < IPV4_HLEN || (h[0] >> 4) != 4)
        goto bad_header;

    uint32_t hlen = (h[0] & 0x0F) * 4u;
    uint32_t total = get_be16(h + 2);

    if (hlen < IPV4_HLEN || hlen > nb->len || total < hlen || total > nb->len)
        goto bad_header;

    if (inet_checksum(h, hlen) != 0)
    {
        count(&stats.bad_checksum);
        netbuf_free(nb);
        return;
    }

    /* Ethernet pads short frames to 60 bytes: keep only the datagram. */
    netbuf_trim(nb, total);

    ipv4_meta_t ip;

    ip.src = get_be32(h + 12);
    ip.dst = get_be32(h + 16);
    ip.protocol = h[9];
    ip.ttl = h[8];
    ip.header = h;
    ip.header_len = hlen;
    ip.broadcast = ip.dst == IPV4_BROADCAST ||
                   (dev->ipv4_netmask && ip.dst == (dev->ipv4_addr | ~dev->ipv4_netmask));

    /*
     * Ours: one of our addresses (weak host model: any interface), or a
     * broadcast. An interface without an address takes everything, so a
     * DHCP client (ROADMAP N5) can hear its offer.
     */
    if (dev->ipv4_addr && !ip.broadcast && !ipv4_is_local(ip.dst))
    {
        count(&stats.not_for_us);
        netbuf_free(nb);
        return;
    }

    if (get_be16(h + 6) & (IP_FLAG_MF | IP_OFFSET))
    {
        count(&stats.fragments);
        netbuf_free(nb);
        return;
    }

    ipv4_protocol_fn fn = find_protocol(ip.protocol);

    if (!fn)
    {
        count(&stats.unknown_protocol);

        /* The rest of the original datagram is still in nb for the error to quote. */
        if (!ip.broadcast)
            icmp_send_error(&ip, nb->data + hlen, nb->len - hlen,
                            ICMP_DEST_UNREACH, ICMP_PROTO_UNREACH);

        netbuf_free(nb);
        return;
    }

    netbuf_pull(nb, hlen);
    count(&stats.delivered);

    fn(dev, nb, &ip);
    return;

bad_header:
    count(&stats.bad_header);
    netbuf_free(nb);
}

void ipv4_get_stats(ipv4_stats_t *out)
{
    uint32_t flags = irq_save();
    *out = stats;
    irq_restore(flags);
}

void ipv4_init(void)
{
    net_register_protocol(ETH_P_IPV4, ipv4_input);
}
