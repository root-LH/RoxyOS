#include "../include/net/socket.h"
#include "../include/net/ipv4.h"
#include "../include/net/icmp.h"
#include "../include/uapi/abi.h"
#include "../include/wait.h"
#include "../include/string.h"

/*
 * SOCK_RAW / IPPROTO_ICMP, the classic BSD way ping works: the program
 * writes whole ICMP messages (checksum included) and reads every ICMP
 * datagram that arrives, IP header first (so it sees the TTL). The kernel
 * still answers echo requests itself.
 */

static socket_t *raw_sockets;
static kmutex_t raw_lock = KMUTEX_INIT;

static void raw_attach(socket_t *so)
{
    kmutex_lock(&raw_lock);
    so->next = raw_sockets;
    raw_sockets = so;
    kmutex_unlock(&raw_lock);
}

static int raw_bind(socket_t *so, uint32_t addr, uint16_t port)
{
    (void)port;                         /* no ports in ICMP */
    so->local_addr = addr;
    return 0;
}

static int raw_connect(socket_t *so, uint32_t addr, uint16_t port, int nonblock)
{
    (void)port;
    (void)nonblock;

    if (!addr)
        return -EINVAL;

    so->remote_addr = addr;
    so->connected = 1;
    return 0;
}

static int raw_send(socket_t *so, netbuf_t *nb, uint32_t addr, uint16_t port)
{
    (void)port;

    if (nb->len < ICMP_HLEN)
    {
        netbuf_free(nb);
        return -EINVAL;
    }

    return ipv4_output(so->local_addr, addr, IPPROTO_ICMP, so->ttl, nb);
}

static void raw_close(socket_t *so)
{
    kmutex_lock(&raw_lock);

    for (socket_t **link = &raw_sockets; *link; link = &(*link)->next)
    {
        if (*link == so)
        {
            *link = so->next;
            break;
        }
    }

    kmutex_unlock(&raw_lock);
}

const sock_proto_t raw_icmp_proto =
{
    .attach = raw_attach,
    .bind = raw_bind,
    .connect = raw_connect,
    .send = raw_send,
    .close = raw_close,
};

void raw_icmp_deliver(const ipv4_meta_t *ip, const netbuf_t *nb)
{
    kmutex_lock(&raw_lock);

    for (socket_t *so = raw_sockets; so; so = so->next)
    {
        if ((so->connected && so->remote_addr != ip->src) ||
            (so->local_addr && so->local_addr != ip->dst))
            continue;

        netbuf_t *copy = netbuf_alloc_size(ip->header_len + nb->len);

        if (!copy)
            break;

        uint8_t *p = netbuf_put(copy, ip->header_len + nb->len);

        if (!p)
        {
            netbuf_free(copy);
            continue;
        }

        memcpy(p, ip->header, ip->header_len);
        memcpy(p + ip->header_len, nb->data, nb->len);
        copy->addr = ip->src;

        sock_queue_rx(so, copy);
    }

    kmutex_unlock(&raw_lock);
}
