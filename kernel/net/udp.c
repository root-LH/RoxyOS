#include "../include/net/udp.h"
#include "../include/net/socket.h"
#include "../include/net/ipv4.h"
#include "../include/net/icmp.h"
#include "../include/net/byteorder.h"
#include "../include/net/checksum.h"
#include "../include/uapi/abi.h"
#include "../include/wait.h"
#include "../include/cpu.h"

/*
 * Bound sockets. One socket per port (no SO_REUSEADDR), except that
 * kernel sockets tied to different interfaces (bound_dev: one DHCP client
 * per interface) may share one.
 */
static socket_t *bound;
static kmutex_t udp_lock = KMUTEX_INIT;
static uint16_t next_ephemeral = UDP_EPHEMERAL_FIRST;

static udp_stats_t stats;

static void count(uint32_t *counter)
{
    uint32_t flags = irq_save();
    (*counter)++;
    irq_restore(flags);
}

/* Checksum over the pseudo header (RFC 768) and the UDP header + data. */
static uint16_t udp_checksum(uint32_t src, uint32_t dst, const uint8_t *udp, uint32_t len)
{
    uint8_t pseudo[12];

    put_be32(pseudo, src);
    put_be32(pseudo + 4, dst);
    pseudo[8] = 0;
    pseudo[9] = IPPROTO_UDP;
    put_be16(pseudo + 10, (uint16_t)len);

    return inet_csum_fold(inet_csum_add(inet_csum_add(0, pseudo, sizeof(pseudo)), udp, len));
}

void udp_push_header(netbuf_t *nb, uint32_t src, uint16_t sport, uint32_t dst, uint16_t dport)
{
    uint8_t *h = netbuf_push(nb, UDP_HLEN);
    uint16_t len = (uint16_t)nb->len;

    put_be16(h, sport);
    put_be16(h + 2, dport);
    put_be16(h + 4, len);
    put_be16(h + 6, 0);

    /* 0 means "no checksum", so a computed 0 is sent as 0xFFFF. */
    uint16_t sum = udp_checksum(src, dst, h, len);
    put_be16(h + 6, sum ? sum : 0xFFFF);

    count(&stats.sent);
}

static socket_t *find_port(uint16_t port)
{
    for (socket_t *s = bound; s; s = s->next)
    {
        if (s->local_port == port)
            return s;
    }

    return 0;
}

/* Would so on port clash with a socket already there? */
static int port_taken(const socket_t *so, uint16_t port)
{
    for (socket_t *s = bound; s; s = s->next)
    {
        if (s->local_port == port &&
            (!s->bound_dev || !so->bound_dev || s->bound_dev == so->bound_dev))
            return 1;
    }

    return 0;
}

/* The socket for a datagram to port that came in on dev: one tied to dev first. */
static socket_t *find_receiver(uint16_t port, const netdev_t *dev)
{
    socket_t *any = 0;

    for (socket_t *s = bound; s; s = s->next)
    {
        if (s->local_port != port)
            continue;

        if (s->bound_dev == dev)
            return s;

        if (!s->bound_dev)
            any = s;
    }

    return any;
}

/* Gives so a port: `port`, or a free ephemeral one if 0. Caller holds udp_lock. */
static int bind_locked(socket_t *so, uint32_t addr, uint16_t port)
{
    if (so->local_port)
        return -EINVAL;

    if (port == 0)
    {
        uint32_t range = UDP_EPHEMERAL_LAST - UDP_EPHEMERAL_FIRST + 1;

        for (uint32_t i = 0; i < range && !port; i++)
        {
            uint16_t p = next_ephemeral;

            next_ephemeral = p == UDP_EPHEMERAL_LAST ? UDP_EPHEMERAL_FIRST : p + 1;

            if (!find_port(p))
                port = p;
        }

        if (!port)
            return -EADDRINUSE;
    }
    else if (port_taken(so, port))
    {
        return -EADDRINUSE;
    }

    so->local_addr = addr;
    so->local_port = port;
    so->next = bound;
    bound = so;

    return 0;
}

static int udp_bind(socket_t *so, uint32_t addr, uint16_t port)
{
    kmutex_lock(&udp_lock);
    int err = bind_locked(so, addr, port);
    kmutex_unlock(&udp_lock);

    return err;
}

/* Sockets that send or connect before bind get an ephemeral port. */
static int autobind(socket_t *so)
{
    int err = 0;

    kmutex_lock(&udp_lock);

    if (!so->local_port)
        err = bind_locked(so, 0, 0);

    kmutex_unlock(&udp_lock);

    return err;
}

static int udp_connect(socket_t *so, uint32_t addr, uint16_t port, int nonblock)
{
    (void)nonblock;                     /* nothing to wait for */

    if (!addr || !port)
        return -EINVAL;

    uint32_t src = ipv4_source_for(addr);

    if (!src)
        return -ENETUNREACH;

    int err = autobind(so);

    if (err)
        return err;

    /* Like Linux: a connected socket's local address becomes the route's source. */
    if (!so->local_addr)
        so->local_addr = src;

    so->remote_addr = addr;
    so->remote_port = port;
    so->connected = 1;

    return 0;
}

static int udp_send(socket_t *so, netbuf_t *nb, uint32_t addr, uint16_t port)
{
    if (!port)
    {
        netbuf_free(nb);
        return -EINVAL;
    }

    /* 65507 bytes: the UDP header and the data must fit in one IPv4 datagram. */
    if (nb->len + UDP_HLEN > IPV4_MAX_PAYLOAD)
    {
        netbuf_free(nb);
        return -EMSGSIZE;
    }

    int err = autobind(so);

    if (err)
    {
        netbuf_free(nb);
        return err;
    }

    uint32_t src = so->local_addr ? so->local_addr : ipv4_source_for(addr);

    if (!src)
    {
        netbuf_free(nb);
        return -ENETUNREACH;
    }

    udp_push_header(nb, src, so->local_port, addr, port);

    return ipv4_output(src, addr, IPPROTO_UDP, so->ttl, nb);
}

static void udp_close(socket_t *so)
{
    kmutex_lock(&udp_lock);

    for (socket_t **link = &bound; *link; link = &(*link)->next)
    {
        if (*link == so)
        {
            *link = so->next;
            break;
        }
    }

    kmutex_unlock(&udp_lock);
}

const sock_proto_t udp_proto =
{
    .attach = 0,
    .bind = udp_bind,
    .connect = udp_connect,
    .send = udp_send,
    .close = udp_close,
};

static void udp_input(netdev_t *dev, netbuf_t *nb, const ipv4_meta_t *ip)
{
    const uint8_t *h = nb->data;

    count(&stats.received);

    uint32_t len = nb->len >= UDP_HLEN ? get_be16(h + 4) : 0;

    if (len < UDP_HLEN || len > nb->len ||
        (get_be16(h + 6) != 0 && udp_checksum(ip->src, ip->dst, h, len) != 0))
    {
        count(&stats.bad);
        netbuf_free(nb);
        return;
    }

    netbuf_trim(nb, len);

    uint16_t sport = get_be16(h);
    uint16_t dport = get_be16(h + 2);

    kmutex_lock(&udp_lock);

    socket_t *so = find_receiver(dport, dev);

    /* Bound to another of our addresses, or connected to someone else: not for it. */
    if (so && ((so->local_addr && so->local_addr != ip->dst && !ip->broadcast) ||
               (so->connected && (so->remote_addr != ip->src || so->remote_port != sport))))
        so = 0;

    if (!so)
    {
        kmutex_unlock(&udp_lock);
        count(&stats.no_port);

        if (!ip->broadcast)
            icmp_send_error(ip, h, len, ICMP_DEST_UNREACH, ICMP_PORT_UNREACH);

        netbuf_free(nb);
        return;
    }

    netbuf_pull(nb, UDP_HLEN);
    nb->addr = ip->src;
    nb->port = sport;

    /* Still under the lock: so cannot be closed and freed meanwhile. */
    if (sock_queue_rx(so, nb) == 0)
        count(&stats.delivered);
    else
        count(&stats.queue_full);

    kmutex_unlock(&udp_lock);
}

void udp_icmp_error(const uint8_t *inner, const uint8_t *udp, uint8_t type, uint8_t code)
{
    uint32_t remote = get_be32(inner + 16);
    uint16_t sport = get_be16(udp);
    uint16_t dport = get_be16(udp + 2);

    int err = (type == ICMP_DEST_UNREACH && code == ICMP_PORT_UNREACH) ? -ECONNREFUSED
                                                                       : -EHOSTUNREACH;

    kmutex_lock(&udp_lock);

    socket_t *so = find_port(sport);

    /* As on Linux, only connected sockets hear about it. */
    if (so && so->connected && so->remote_addr == remote && so->remote_port == dport)
        sock_set_error(so, err);

    kmutex_unlock(&udp_lock);
}

void udp_get_stats(udp_stats_t *out)
{
    uint32_t flags = irq_save();
    *out = stats;
    irq_restore(flags);
}

void udp_init(void)
{
    ipv4_register_protocol(IPPROTO_UDP, udp_input);
}
