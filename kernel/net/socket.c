#include "../include/net/socket.h"
#include "../include/net/ipv4.h"
#include "../include/net/tcp.h"
#include "../include/uapi/abi.h"
#include "../include/memory.h"
#include "../include/string.h"
#include "../include/cpu.h"
#include "../include/pit.h"
#include "../include/poll.h"

extern const sock_proto_t udp_proto;
extern const sock_proto_t raw_icmp_proto;
extern const sock_proto_t tcp_proto;

/* Every socket, for sock_get_info. Changed with interrupts off. */
static socket_t *all_sockets;

static void sock_unlink(socket_t *so)
{
    uint32_t flags = irq_save();

    for (socket_t **link = &all_sockets; *link; link = &(*link)->all_next)
    {
        if (*link == so)
        {
            *link = so->all_next;
            break;
        }
    }

    irq_restore(flags);
}

socket_t *sock_alloc(int type, int protocol, const sock_proto_t *proto)
{
    socket_t *so = kmalloc(sizeof(socket_t));

    if (!so)
        return 0;

    memset(so, 0, sizeof(*so));
    so->type = type;
    so->protocol = protocol;
    so->proto = proto;

    uint32_t flags = irq_save();
    so->all_next = all_sockets;
    all_sockets = so;
    irq_restore(flags);

    return so;
}

int sock_create(int domain, int type, int protocol, socket_t **out)
{
    const sock_proto_t *proto;

    if (domain != AF_INET)
        return -EAFNOSUPPORT;

    switch (type)
    {
        case SOCK_DGRAM:
            if (protocol != 0 && protocol != IPPROTO_UDP)
                return -EPROTONOSUPPORT;

            protocol = IPPROTO_UDP;
            proto = &udp_proto;
            break;

        case SOCK_RAW:
            if (protocol != IPPROTO_ICMP)
                return -EPROTONOSUPPORT;

            proto = &raw_icmp_proto;
            break;

        case SOCK_STREAM:
            if (protocol != 0 && protocol != IPPROTO_TCP)
                return -EPROTONOSUPPORT;

            protocol = IPPROTO_TCP;
            proto = &tcp_proto;
            break;

        default:
            return -EINVAL;
    }

    socket_t *so = sock_alloc(type, protocol, proto);

    if (!so)
        return -ENOMEM;

    if (proto->attach)
        proto->attach(so);

    /* TCP: the connection block could not be allocated. */
    if (type == SOCK_STREAM && !so->pcb)
    {
        sock_unlink(so);
        kfree(so);
        return -ENOMEM;
    }

    *out = so;
    return 0;
}

void sock_close(socket_t *so)
{
    so->proto->close(so);

    uint32_t flags = irq_save();
    netbuf_queue_purge(&so->rx);
    so->rx_bytes = 0;
    irq_restore(flags);

    sock_unlink(so);
    kfree(so);
}

int sock_bind(socket_t *so, uint32_t addr, uint16_t port)
{
    if (addr && !ipv4_is_local(addr))
        return -EADDRNOTAVAIL;

    return so->proto->bind(so, addr, port);
}

int sock_connect(socket_t *so, uint32_t addr, uint16_t port, int nonblock)
{
    return so->proto->connect(so, addr, port, nonblock);
}

int sock_sendto(socket_t *so, const void *buf, uint32_t len, int flags,
                const uint32_t *to_addr, const uint16_t *to_port)
{
    if (so->proto->stream_send)
        return so->proto->stream_send(so, buf, len, flags);

    uint32_t addr;
    uint16_t port;

    if (to_addr)
    {
        addr = *to_addr;
        port = *to_port;
    }
    else if (so->connected)
    {
        addr = so->remote_addr;
        port = so->remote_port;
    }
    else
    {
        return -EDESTADDRREQ;
    }

    if (ipv4_is_broadcast(addr) && !so->broadcast)
        return -EACCES;

    /* A datagram larger than the MTU is sent in fragments, up to IPv4's limit. */
    if (len > IPV4_MAX_PAYLOAD)
        return -EMSGSIZE;

    netbuf_t *nb = netbuf_alloc_size(len);

    if (!nb)
        return -ENOMEM;

    memcpy(netbuf_put(nb, len), buf, len);

    int err = so->proto->send(so, nb, addr, port);

    return err < 0 ? err : (int)len;
}

int sock_recvfrom(socket_t *so, void *buf, uint32_t len, int flags,
                  uint32_t *from_addr, uint16_t *from_port)
{
    if (so->proto->stream_recv)
    {
        int n = so->proto->stream_recv(so, buf, len, flags);

        if (from_addr)
            *from_addr = so->remote_addr;

        if (from_port)
            *from_port = so->remote_port;

        return n;
    }

    uint32_t irq = irq_save();
    uint32_t deadline = pit_get_ticks() + so->rcv_timeout;

    while (!so->rx.head)
    {
        if (so->error)
        {
            int err = so->error;

            so->error = 0;
            irq_restore(irq);
            return err;
        }

        if (flags & MSG_DONTWAIT)
        {
            irq_restore(irq);
            return -EAGAIN;
        }

        int r;

        if (so->rcv_timeout)
        {
            int32_t left = (int32_t)(deadline - pit_get_ticks());

            if (left <= 0)
            {
                irq_restore(irq);
                return -EAGAIN;
            }

            r = wait_queue_sleep_timeout(&so->readable, 1, (uint32_t)left);
        }
        else
        {
            r = wait_queue_sleep(&so->readable, 1);
        }

        if (r < 0)
        {
            irq_restore(irq);
            return -EINTR;
        }
    }

    /* Copied with interrupts off: another reader of a shared socket cannot take it meanwhile. */
    netbuf_t *nb = so->rx.head;
    uint32_t n = nb->len < len ? nb->len : len;

    memcpy(buf, nb->data, n);

    if (from_addr)
        *from_addr = nb->addr;

    if (from_port)
        *from_port = nb->port;

    if (!(flags & MSG_PEEK))
    {
        netbuf_dequeue(&so->rx);
        so->rx_bytes -= nb->len;
    }

    irq_restore(irq);

    if (!(flags & MSG_PEEK))
        netbuf_free(nb);

    return (int)n;
}

int sock_getname(socket_t *so, int peer, uint32_t *addr, uint16_t *port)
{
    if (peer)
    {
        if (!so->connected)
            return -ENOTCONN;

        *addr = so->remote_addr;
        *port = so->remote_port;
        return 0;
    }

    *addr = so->local_addr;
    *port = so->local_port;
    return 0;
}

int sock_queue_rx(socket_t *so, netbuf_t *nb)
{
    uint32_t flags = irq_save();

    if (so->rx_bytes + nb->len > SOCK_RCVBUF)
    {
        irq_restore(flags);
        netbuf_free(nb);
        return -1;
    }

    netbuf_enqueue(&so->rx, nb);
    so->rx_bytes += nb->len;
    wait_queue_wake_all(&so->readable);
    poll_wake();

    irq_restore(flags);
    return 0;
}

void sock_set_error(socket_t *so, int err)
{
    uint32_t flags = irq_save();

    so->error = err;
    wait_queue_wake_all(&so->readable);
    poll_wake();

    irq_restore(flags);
}

uint32_t sock_pending(socket_t *so)
{
    return so->proto->pending ? so->proto->pending(so) : so->rx_bytes;
}

int sock_poll(socket_t *so)
{
    if (so->proto->poll)
        return so->proto->poll(so);

    /* Datagrams: sending never waits; a queued datagram or an error can be read. */
    uint32_t flags = irq_save();
    int r = POLLOUT;

    if (so->rx.head)
        r |= POLLIN;

    if (so->error)
        r |= POLLIN | POLLERR;

    irq_restore(flags);
    return r;
}

int sock_listen(socket_t *so, int backlog)
{
    return so->proto->listen ? so->proto->listen(so, backlog) : -EOPNOTSUPP;
}

int sock_accept(socket_t *so, socket_t **out, int nonblock)
{
    return so->proto->accept ? so->proto->accept(so, out, nonblock) : -EOPNOTSUPP;
}

int sock_shutdown(socket_t *so, int how)
{
    if (how != SHUT_RD && how != SHUT_WR && how != SHUT_RDWR)
        return -EINVAL;

    return so->proto->shutdown ? so->proto->shutdown(so, how) : -EOPNOTSUPP;
}

/* struct timeval as two 32-bit words. */
static uint32_t timeval_to_ticks(const int32_t tv[2])
{
    if (tv[0] < 0 || tv[1] < 0)
        return 0;

    uint32_t us_per_tick = 1000000 / PIT_HZ;

    /* Round up, so a short nonzero timeout does not become "forever". */
    return (uint32_t)tv[0] * PIT_HZ + ((uint32_t)tv[1] + us_per_tick - 1) / us_per_tick;
}

int sock_setsockopt(socket_t *so, int level, int name, const void *value, uint32_t len)
{
    int32_t v = 0;

    if (len >= sizeof(int32_t))
        memcpy(&v, value, sizeof(v));

    if (level == SOL_SOCKET)
    {
        switch (name)
        {
            case SO_BROADCAST:
                if (len < sizeof(int32_t))
                    return -EINVAL;

                so->broadcast = v != 0;
                return 0;

            case SO_RCVTIMEO:
            case SO_SNDTIMEO:
            {
                int32_t tv[2];

                if (len < sizeof(tv))
                    return -EINVAL;

                memcpy(tv, value, sizeof(tv));

                if (name == SO_RCVTIMEO)
                    so->rcv_timeout = timeval_to_ticks(tv);

                return 0;
            }

            default:
                return -ENOPROTOOPT;
        }
    }

    if (level == IPPROTO_IP && name == IP_TTL)
    {
        if (len < sizeof(int32_t) || v < 1 || v > 255)
            return -EINVAL;

        so->ttl = (uint8_t)v;
        return 0;
    }

    /* Segments are sent as soon as there is data (no Nagle), so this changes nothing. */
    if (level == IPPROTO_TCP && name == TCP_NODELAY && so->type == SOCK_STREAM)
        return len < sizeof(int32_t) ? -EINVAL : 0;

    return -ENOPROTOOPT;
}

int sock_getsockopt(socket_t *so, int level, int name, void *value, uint32_t *len)
{
    int32_t v;

    if (level == SOL_SOCKET && (name == SO_RCVTIMEO || name == SO_SNDTIMEO))
    {
        uint32_t ticks = name == SO_RCVTIMEO ? so->rcv_timeout : 0;
        int32_t tv[2] = { (int32_t)(ticks / PIT_HZ), (int32_t)(ticks % PIT_HZ) * (1000000 / PIT_HZ) };

        if (*len < sizeof(tv))
            return -EINVAL;

        memcpy(value, tv, sizeof(tv));
        *len = sizeof(tv);
        return 0;
    }

    if (level == SOL_SOCKET)
    {
        switch (name)
        {
            case SO_TYPE:      v = so->type; break;
            case SO_BROADCAST: v = so->broadcast; break;
            case SO_RCVBUF:    v = so->type == SOCK_STREAM ? TCP_RCVBUF : SOCK_RCVBUF; break;
            case SO_SNDBUF:    v = so->type == SOCK_STREAM ? TCP_SNDBUF : IPV4_MAX_PAYLOAD; break;

            case SO_ERROR:
            {
                uint32_t flags = irq_save();
                v = -so->error;
                so->error = 0;
                irq_restore(flags);
                break;
            }

            default:
                return -ENOPROTOOPT;
        }
    }
    else if (level == IPPROTO_IP && name == IP_TTL)
    {
        v = so->ttl ? so->ttl : IPV4_DEFAULT_TTL;
    }
    else if (level == IPPROTO_TCP && name == TCP_NODELAY && so->type == SOCK_STREAM)
    {
        v = 1;
    }
    else
    {
        return -ENOPROTOOPT;
    }

    if (*len < sizeof(v))
        return -EINVAL;

    memcpy(value, &v, sizeof(v));
    *len = sizeof(v);
    return 0;
}

int sock_get_info(int index, sock_info_t *out)
{
    if (index < 0)
        return 0;

    memset(out, 0, sizeof(*out));

    /* TCP: from the connection blocks, which outlive their sockets. */
    tcp_conn_info_t c;
    int i = 0;

    while (tcp_get_conn(i, &c))
    {
        if (i == index)
        {
            out->type = SOCK_STREAM;
            out->protocol = IPPROTO_TCP;
            out->local_addr = c.local_addr;
            out->local_port = c.local_port;
            out->remote_addr = c.remote_addr;
            out->remote_port = c.remote_port;
            out->state = tcp_state_name(c.state);
            out->recv_queued = c.recv_queued;
            out->send_queued = c.send_queued;
            out->so = c.so;
            return 1;
        }

        i++;
    }

    index -= i;
    out->state = "";

    uint32_t flags = irq_save();
    socket_t *so = all_sockets;

    for (;; so = so->all_next)
    {
        while (so && so->type == SOCK_STREAM)
            so = so->all_next;

        if (!so || index-- == 0)
            break;
    }

    if (so)
    {
        out->type = so->type;
        out->protocol = so->protocol;
        out->local_addr = so->local_addr;
        out->local_port = so->local_port;

        if (so->connected)
        {
            out->remote_addr = so->remote_addr;
            out->remote_port = so->remote_port;
        }

        out->recv_queued = so->rx_bytes;
        out->so = so;
    }

    irq_restore(flags);
    return so != 0;
}
