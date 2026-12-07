#include "../include/net/icmp.h"
#include "../include/net/byteorder.h"
#include "../include/net/checksum.h"
#include "../include/net/udp.h"
#include "../include/net/tcp.h"
#include "../include/uapi/abi.h"
#include "../include/wait.h"
#include "../include/cpu.h"
#include "../include/pit.h"
#include "../include/string.h"
#include "../include/printk.h"

/* Echo identifier of kernel pings ("Ro"). */
#define PING_ID 0x526F

static icmp_stats_t stats;

static void count(uint32_t *counter)
{
    uint32_t flags = irq_save();
    (*counter)++;
    irq_restore(flags);
}

/* ---- The one ping in flight (icmp_ping) ---- */

static kmutex_t ping_lock = KMUTEX_INIT;
static wait_queue_t ping_wait = WAIT_QUEUE_INIT;

static struct
{
    int active;
    int done;
    uint16_t seq;
    uint32_t size;
    uint32_t sent_tick;
    icmp_ping_result_t result;
} ping;

static uint8_t ping_byte(uint32_t i)
{
    return (uint8_t)(0x20 + i % 0x5F);      /* printable, like ping's pattern */
}

/* netd: a reply or an error for the ping in flight. */
static void ping_answer(uint32_t from, uint8_t ttl, uint32_t bytes, uint8_t type, uint8_t code)
{
    uint32_t flags = irq_save();

    ping.result.from = from;
    ping.result.ttl = ttl;
    ping.result.bytes = bytes;
    ping.result.error_type = type;
    ping.result.error_code = code;
    ping.result.rtt_ms = (pit_get_ticks() - ping.sent_tick) * (1000 / PIT_HZ);
    ping.done = 1;

    wait_queue_wake_all(&ping_wait);
    irq_restore(flags);
}

int icmp_ping(uint32_t dst, uint16_t seq, uint32_t size, uint32_t timeout_ticks,
              icmp_ping_result_t *res)
{
    /* Over the MTU it goes out in fragments; past the largest datagram, refused. */
    if (size > IPV4_MAX_PAYLOAD - ICMP_HLEN)
        return -EMSGSIZE;

    netbuf_t *nb = netbuf_alloc_size(ICMP_HLEN + size);

    if (!nb)
        return -ENOMEM;

    uint8_t *m = netbuf_put(nb, ICMP_HLEN + size);

    if (!m)
    {
        netbuf_free(nb);
        return -EMSGSIZE;
    }

    m[0] = ICMP_ECHO_REQUEST;
    m[1] = 0;
    put_be16(m + 2, 0);
    put_be16(m + 4, PING_ID);
    put_be16(m + 6, seq);

    for (uint32_t i = 0; i < size; i++)
        m[ICMP_HLEN + i] = ping_byte(i);

    put_be16(m + 2, inet_checksum(m, ICMP_HLEN + size));

    kmutex_lock(&ping_lock);

    uint32_t flags = irq_save();
    ping.active = 1;
    ping.done = 0;
    ping.seq = seq;
    ping.size = size;
    ping.sent_tick = pit_get_ticks();
    irq_restore(flags);

    int err = ipv4_output(0, dst, IPPROTO_ICMP, 0, nb);

    if (!err)
    {
        uint32_t deadline = ping.sent_tick + timeout_ticks;

        flags = irq_save();

        while (!ping.done)
        {
            int32_t left = (int32_t)(deadline - pit_get_ticks());

            if (left <= 0)
            {
                err = -ETIMEDOUT;
                break;
            }

            if (wait_queue_sleep_timeout(&ping_wait, 1, (uint32_t)left) < 0)
            {
                err = -EINTR;
                break;
            }
        }

        if (!err)
            *res = ping.result;

        irq_restore(flags);
    }

    ping.active = 0;
    kmutex_unlock(&ping_lock);

    return err;
}

/* ---- Sending ---- */

int icmp_send_error(const ipv4_meta_t *ip, const uint8_t *payload, uint32_t payload_len,
                    uint8_t type, uint8_t code)
{
    /* Never about broadcasts, unknown senders, or other ICMP errors (RFC 1122 3.2.2). */
    if (ip->broadcast || ip->src == 0 || ip->src == IPV4_BROADCAST)
        return -EINVAL;

    if (ip->protocol == IPPROTO_ICMP && payload_len > 0 &&
        payload[0] != ICMP_ECHO_REQUEST && payload[0] != ICMP_ECHO_REPLY)
        return -EINVAL;

    uint32_t quote = payload_len < 8 ? payload_len : 8;
    netbuf_t *nb = netbuf_alloc();

    if (!nb)
        return -ENOMEM;

    uint8_t *m = netbuf_put(nb, ICMP_HLEN + ip->header_len + quote);

    m[0] = type;
    m[1] = code;
    put_be16(m + 2, 0);
    put_be32(m + 4, 0);                 /* unused */
    memcpy(m + ICMP_HLEN, ip->header, ip->header_len);
    memcpy(m + ICMP_HLEN + ip->header_len, payload, quote);
    put_be16(m + 2, inet_checksum(m, nb->len));

    count(&stats.errors_sent);

    return ipv4_output(0, ip->src, IPPROTO_ICMP, 0, nb);
}

const char *icmp_error_name(uint8_t type, uint8_t code)
{
    if (type == ICMP_TIME_EXCEEDED)
        return code == ICMP_FRAG_TIME_EXCEEDED ? "Fragment reassembly time exceeded"
                                               : "Time to live exceeded";

    if (type != ICMP_DEST_UNREACH)
        return "ICMP error";

    switch (code)
    {
        case ICMP_NET_UNREACH:   return "Destination net unreachable";
        case ICMP_HOST_UNREACH:  return "Destination host unreachable";
        case ICMP_PROTO_UNREACH: return "Destination protocol unreachable";
        case ICMP_PORT_UNREACH:  return "Destination port unreachable";
        case ICMP_FRAG_NEEDED:   return "Fragmentation needed";
        default:                 return "Destination unreachable";
    }
}

/* ---- Receiving ---- */

static void echo_request(netbuf_t *nb, const ipv4_meta_t *ip)
{
    count(&stats.echo_requests);

    /* No answers to broadcast pings (smurf amplification). */
    if (ip->broadcast)
    {
        netbuf_free(nb);
        return;
    }

    /* Same message back: only the type and the checksum change. */
    uint8_t *m = nb->data;

    m[0] = ICMP_ECHO_REPLY;
    put_be16(m + 2, 0);
    put_be16(m + 2, inet_checksum(m, nb->len));

    count(&stats.echo_replies_sent);
    ipv4_output(ip->dst, ip->src, IPPROTO_ICMP, 0, nb);
}

static void echo_reply(netbuf_t *nb, const ipv4_meta_t *ip)
{
    const uint8_t *m = nb->data;

    count(&stats.echo_replies);

    if (!ping.active || ping.done || get_be16(m + 4) != PING_ID || get_be16(m + 6) != ping.seq)
        return;

    uint32_t size = nb->len - ICMP_HLEN;

    /* The payload must come back unchanged. */
    if (size != ping.size)
        return;

    for (uint32_t i = 0; i < size; i++)
    {
        if (m[ICMP_HLEN + i] != ping_byte(i))
            return;
    }

    ping_answer(ip->src, ip->ttl, size, 0, 0);
}

static void error_received(netbuf_t *nb, const ipv4_meta_t *ip)
{
    const uint8_t *m = nb->data;

    count(&stats.errors_received);

    /* The quoted datagram: an IP header and at least 8 bytes of its payload. */
    const uint8_t *inner = m + ICMP_HLEN;
    uint32_t inner_len = nb->len - ICMP_HLEN;

    if (inner_len < IPV4_HLEN || (inner[0] >> 4) != 4)
        return;

    uint32_t hlen = (inner[0] & 0x0F) * 4u;

    if (hlen < IPV4_HLEN || inner_len < hlen + 8)
        return;

    const uint8_t *quoted = inner + hlen;
    uint32_t dst = get_be32(inner + 16);

    klog("[icmp] %s from %u.%u.%u.%u about %u.%u.%u.%u (protocol %u)\n",
         icmp_error_name(m[0], m[1]), ip->src >> 24, (ip->src >> 16) & 0xFF,
         (ip->src >> 8) & 0xFF, ip->src & 0xFF, dst >> 24, (dst >> 16) & 0xFF,
         (dst >> 8) & 0xFF, dst & 0xFF, inner[9]);

    if (inner[9] == IPPROTO_UDP)
        udp_icmp_error(inner, quoted, m[0], m[1]);
    else if (inner[9] == IPPROTO_TCP)
        tcp_icmp_error(inner, quoted, m[0], m[1]);

    /* About our ping? */
    if (ping.active && !ping.done && inner[9] == IPPROTO_ICMP &&
        quoted[0] == ICMP_ECHO_REQUEST && get_be16(quoted + 4) == PING_ID &&
        get_be16(quoted + 6) == ping.seq)
        ping_answer(ip->src, ip->ttl, 0, m[0], m[1]);
}

static void icmp_input(netdev_t *dev, netbuf_t *nb, const ipv4_meta_t *ip)
{
    (void)dev;

    count(&stats.received);

    if (nb->len < ICMP_HLEN || inet_checksum(nb->data, nb->len) != 0)
    {
        count(&stats.bad);
        netbuf_free(nb);
        return;
    }

    /* Raw ICMP sockets (ping) see everything, before it is answered or freed. */
    raw_icmp_deliver(ip, nb);

    switch (nb->data[0])
    {
        case ICMP_ECHO_REQUEST:
            echo_request(nb, ip);
            return;                     /* nb was reused for the reply */

        case ICMP_ECHO_REPLY:
            echo_reply(nb, ip);
            break;

        case ICMP_DEST_UNREACH:
        case ICMP_TIME_EXCEEDED:
            error_received(nb, ip);
            break;

        default:
            break;
    }

    netbuf_free(nb);
}

void icmp_get_stats(icmp_stats_t *out)
{
    uint32_t flags = irq_save();
    *out = stats;
    irq_restore(flags);
}

void icmp_init(void)
{
    ipv4_register_protocol(IPPROTO_ICMP, icmp_input);
}
