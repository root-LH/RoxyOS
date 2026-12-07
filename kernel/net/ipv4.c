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
#include "../include/pit.h"

#define IPV4_MAX_PROTOCOLS 8

#define IP_FLAG_DF   0x4000
#define IP_FLAG_MF   0x2000
#define IP_OFFSET    0x1FFF

/* Largest datagram (header included) and payload. */
#define IPV4_MAX_TOTAL 65535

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

/* Fills in a 20-byte header (checksum included). frag = flags and fragment offset (8-byte units). */
static void build_header(uint8_t *h, uint32_t total, uint16_t id, uint16_t frag, uint8_t ttl,
                         uint8_t protocol, uint32_t src, uint32_t dst)
{
    h[0] = 0x45;                        /* version 4, 5 words */
    h[1] = 0;                           /* TOS */
    put_be16(h + 2, (uint16_t)total);
    put_be16(h + 4, id);
    put_be16(h + 6, frag);
    h[8] = ttl ? ttl : IPV4_DEFAULT_TTL;
    h[9] = protocol;
    put_be16(h + 10, 0);
    put_be32(h + 12, src);
    put_be32(h + 16, dst);
    put_be16(h + 10, inet_checksum(h, IPV4_HLEN));
}

static uint16_t new_id(void)
{
    uint32_t flags = irq_save();
    uint16_t id = next_id++;
    stats.sent++;
    irq_restore(flags);

    return id;
}

/*
 * A payload too big for dev's MTU goes out in fragments (RFC 791): every
 * one but the last carries a multiple of 8 bytes and MF. Consumes nb.
 */
static int send_fragments(netdev_t *dev, uint32_t next_hop, uint32_t src, uint32_t dst,
                          uint8_t protocol, uint8_t ttl, netbuf_t *nb)
{
    uint32_t per = (dev->mtu - IPV4_HLEN) & ~7u;
    uint16_t id = new_id();
    int err = 0;

    for (uint32_t off = 0; off < nb->len && !err; off += per)
    {
        uint32_t n = nb->len - off < per ? nb->len - off : per;
        int more = off + n < nb->len;
        netbuf_t *f = netbuf_alloc();

        if (!f)
        {
            err = -ENOMEM;
            break;
        }

        memcpy(netbuf_put(f, n), nb->data + off, n);

        uint8_t *h = netbuf_push(f, IPV4_HLEN);

        build_header(h, f->len, id, (uint16_t)((more ? IP_FLAG_MF : 0) | (off / 8)), ttl,
                     protocol, src, dst);
        count(&stats.fragments_sent);

        if (arp_output(dev, next_hop, ETH_P_IPV4, f) != 0)
            err = -EHOSTUNREACH;
    }

    netbuf_free(nb);
    return err;
}

/*
 * Prepends the IP header and sends nb through dev to next_hop. Consumes
 * nb. Payloads larger than the MTU are fragmented unless df (TCP sizes
 * its segments to the MTU and sends with DF).
 */
static int send_via(netdev_t *dev, uint32_t next_hop, uint32_t src, uint32_t dst,
                    uint8_t protocol, uint8_t ttl, int df, netbuf_t *nb)
{
    if (!(dev->flags & NETDEV_UP))
    {
        netbuf_free(nb);
        return -ENETDOWN;
    }

    if (nb->len + IPV4_HLEN > IPV4_MAX_TOTAL || (df && nb->len + IPV4_HLEN > dev->mtu))
    {
        count(&stats.too_big);
        netbuf_free(nb);
        return -EMSGSIZE;
    }

    if (nb->len + IPV4_HLEN > dev->mtu)
        return send_fragments(dev, next_hop, src, dst, protocol, ttl, nb);

    uint8_t *h = netbuf_push(nb, IPV4_HLEN);

    if (!h)
    {
        netbuf_free(nb);
        return -ENOMEM;
    }

    build_header(h, nb->len, new_id(), df ? IP_FLAG_DF : 0, ttl, protocol, src, dst);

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

    return send_via(dev, next_hop, src, dst, protocol, ttl, protocol == IPPROTO_TCP, nb);
}

int ipv4_output_dev(netdev_t *dev, uint32_t src, uint32_t dst, uint8_t protocol, netbuf_t *nb)
{
    return send_via(dev, dst, src, dst, protocol, 0, 0, nb);
}

/* ---- Reassembly (RFC 791, RFC 815) ---- */

/*
 * Fragments of one datagram wait here, sorted by offset (in nb->addr),
 * nb->data at their payload. When they cover it from 0 to the end the
 * last fragment gave, they are copied into one buffer. Only netd touches
 * this (input and the timer), so it needs no lock.
 */
typedef struct
{
    int used;
    uint32_t src, dst;
    uint16_t id;
    uint8_t protocol;
    netbuf_t *frags;
    uint32_t nfrags;
    uint32_t held;                  /* payload bytes in frags */
    uint32_t total;                 /* payload length, 0 until the last fragment came */
    uint8_t header[60];             /* the first fragment's header (offset 0), for the result */
    uint32_t header_len;            /* 0 until the first fragment came */
    uint32_t expires;               /* ticks */
} reass_t;

static reass_t reass[IPV4_REASS_MAX];
static uint32_t reass_bytes;        /* held over all of them */

static void reass_drop(reass_t *r)
{
    netbuf_t *f = r->frags;

    while (f)
    {
        netbuf_t *next = f->next;
        netbuf_free(f);
        f = next;
    }

    reass_bytes -= r->held;
    r->used = 0;
    r->frags = 0;
}

static reass_t *reass_find(uint32_t src, uint32_t dst, uint16_t id, uint8_t protocol)
{
    reass_t *free_slot = 0;

    for (int i = 0; i < IPV4_REASS_MAX; i++)
    {
        reass_t *r = &reass[i];

        if (!r->used)
        {
            if (!free_slot)
                free_slot = r;
            continue;
        }

        if (r->src == src && r->dst == dst && r->id == id && r->protocol == protocol)
            return r;
    }

    if (!free_slot)
    {
        /* Full: the oldest gives way. */
        free_slot = &reass[0];

        for (int i = 1; i < IPV4_REASS_MAX; i++)
        {
            if ((int32_t)(reass[i].expires - free_slot->expires) < 0)
                free_slot = &reass[i];
        }

        count(&stats.reass_failed);
        reass_drop(free_slot);
    }

    memset(free_slot, 0, sizeof(*free_slot));
    free_slot->used = 1;
    free_slot->src = src;
    free_slot->dst = dst;
    free_slot->id = id;
    free_slot->protocol = protocol;
    free_slot->expires = pit_get_ticks() + ms_to_ticks(IPV4_REASS_TIMEOUT_MS);

    return free_slot;
}

/* Builds the whole datagram (header first) once every byte is there, else returns 0. */
static netbuf_t *reass_complete(reass_t *r)
{
    if (!r->total || !r->header_len)
        return 0;

    uint32_t covered = 0;

    for (netbuf_t *f = r->frags; f; f = f->next)
    {
        if (f->addr > covered)
            return 0;                   /* a hole */

        if (f->addr + f->len > covered)
            covered = f->addr + f->len;
    }

    if (covered < r->total)
        return 0;

    netbuf_t *nb = netbuf_alloc_size(r->header_len + r->total);

    if (!nb)
    {
        count(&stats.reass_failed);
        reass_drop(r);
        return 0;
    }

    uint8_t *p = netbuf_put(nb, r->header_len + r->total);

    memcpy(p, r->header, r->header_len);

    for (netbuf_t *f = r->frags; f; f = f->next)
    {
        if (f->addr < r->total)
        {
            uint32_t n = f->len < r->total - f->addr ? f->len : r->total - f->addr;
            memcpy(p + r->header_len + f->addr, f->data, n);
        }
    }

    put_be16(p + 2, (uint16_t)(r->header_len + r->total));
    put_be16(p + 6, 0);
    put_be16(p + 10, 0);
    put_be16(p + 10, inet_checksum(p, r->header_len));

    count(&stats.reassembled);
    reass_drop(r);
    return nb;
}

/*
 * A fragment (nb->data at its IP header, already checked). Returns the
 * whole datagram when this was the missing piece, else 0. Consumes nb.
 */
static netbuf_t *reassemble(netbuf_t *nb, uint32_t hlen)
{
    const uint8_t *h = nb->data;
    uint16_t frag = get_be16(h + 6);
    uint32_t off = (frag & IP_OFFSET) * 8u;
    uint32_t len = nb->len - hlen;
    int more = (frag & IP_FLAG_MF) != 0;

    count(&stats.fragments);

    /* Past the largest datagram, or a middle piece that is not a multiple of 8. */
    if (off + len + hlen > IPV4_MAX_TOTAL || (more && (len & 7)) || (more && len == 0))
    {
        count(&stats.reass_failed);
        netbuf_free(nb);
        return 0;
    }

    reass_t *r = reass_find(get_be32(h + 12), get_be32(h + 16), get_be16(h + 4), h[9]);

    if (r->nfrags >= IPV4_REASS_FRAGS_MAX || reass_bytes + len > IPV4_REASS_BYTES_MAX ||
        (!more && r->total && r->total != off + len) || (r->total && off + len > r->total))
    {
        count(&stats.reass_failed);
        reass_drop(r);
        netbuf_free(nb);
        return 0;
    }

    if (!more)
        r->total = off + len;

    if (off == 0 && !r->header_len)
    {
        memcpy(r->header, h, hlen);
        r->header_len = hlen;
    }

    netbuf_pull(nb, hlen);
    nb->addr = off;

    /* Sorted by offset; overlaps are kept and the later copy wins where they meet. */
    netbuf_t **link = &r->frags;

    while (*link && (*link)->addr <= off)
        link = &(*link)->next;

    nb->next = *link;
    *link = nb;
    r->nfrags++;
    r->held += len;
    reass_bytes += len;

    return reass_complete(r);
}

void ipv4_timer(void)
{
    for (int i = 0; i < IPV4_REASS_MAX; i++)
    {
        reass_t *r = &reass[i];

        if (!r->used || (int32_t)(pit_get_ticks() - r->expires) < 0)
            continue;

        count(&stats.reass_failed);

        /* RFC 792: time exceeded during reassembly, if the first fragment (to quote) came. */
        if (r->header_len && r->frags && r->frags->addr == 0)
        {
            ipv4_meta_t ip;

            memset(&ip, 0, sizeof(ip));
            ip.src = r->src;
            ip.dst = r->dst;
            ip.protocol = r->protocol;
            ip.header = r->header;
            ip.header_len = r->header_len;

            icmp_send_error(&ip, r->frags->data, r->frags->len, ICMP_TIME_EXCEEDED,
                            ICMP_FRAG_TIME_EXCEEDED);
        }

        reass_drop(r);
    }
}

/* ---- Receiving ---- */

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

    uint32_t dst = get_be32(h + 16);
    int broadcast = dst == IPV4_BROADCAST ||
                    (dev->ipv4_netmask && dst == (dev->ipv4_addr | ~dev->ipv4_netmask));

    /*
     * Ours: one of our addresses (weak host model: any interface), or a
     * broadcast. An interface without an address takes everything, so a
     * DHCP client (ROADMAP N5) can hear its offer.
     */
    if (dev->ipv4_addr && !broadcast && !ipv4_is_local(dst))
    {
        count(&stats.not_for_us);
        netbuf_free(nb);
        return;
    }

    if (get_be16(h + 6) & (IP_FLAG_MF | IP_OFFSET))
    {
        nb = reassemble(nb, hlen);

        if (!nb)
            return;

        h = nb->data;
        hlen = (h[0] & 0x0F) * 4u;
    }

    ipv4_meta_t ip;

    ip.src = get_be32(h + 12);
    ip.dst = dst;
    ip.protocol = h[9];
    ip.ttl = h[8];
    ip.header = h;
    ip.header_len = hlen;
    ip.broadcast = (uint8_t)broadcast;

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
