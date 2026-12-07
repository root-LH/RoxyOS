#include "../include/net/dhcp.h"
#include "../include/net/socket.h"
#include "../include/net/ipv4.h"
#include "../include/net/udp.h"
#include "../include/net/byteorder.h"
#include "../include/uapi/abi.h"
#include "../include/process.h"
#include "../include/scheduler.h"
#include "../include/wait.h"
#include "../include/cpu.h"
#include "../include/pit.h"
#include "../include/printk.h"
#include "../include/string.h"
#include "../include/memory.h"
#include "../include/file.h"
#include "../include/vfs.h"

/* BOOTP/DHCP message (RFC 2131 section 2) */
#define BOOTREQUEST      1
#define BOOTREPLY        2
#define HTYPE_ETHERNET   1
#define DHCP_MAGIC       0x63825363u
#define DHCP_OPTIONS     240        /* op ... file, then the magic cookie */
#define DHCP_SEND_LEN    300        /* what we send: the BOOTP minimum, some servers want it */

/* Message types (option 53) */
#define DHCPDISCOVER     1
#define DHCPOFFER        2
#define DHCPREQUEST      3
#define DHCPACK          5
#define DHCPNAK          6

/* Options (RFC 2132) */
#define OPT_PAD          0
#define OPT_SUBNET_MASK  1
#define OPT_ROUTER       3
#define OPT_DNS          6
#define OPT_HOSTNAME     12
#define OPT_REQUESTED_IP 50
#define OPT_LEASE_TIME   51
#define OPT_MSG_TYPE     53
#define OPT_SERVER_ID    54
#define OPT_PARAM_LIST   55
#define OPT_MAX_SIZE     57
#define OPT_RENEWAL_T1   58
#define OPT_REBINDING_T2 59
#define OPT_CLIENT_ID    61
#define OPT_END          255

/*
 * Timing. A DISCOVER or REQUEST is retried after 1, 2 then 4 s, so with
 * no server the boot falls back to the static address after 7 s. While
 * renewing, a request is repeated after half the time left (at least a
 * minute), as RFC 2131 4.4.5 says.
 */
#define TRIES            3
#define FIRST_WAIT_MS    1000
#define ROUNDS           3          /* offer/request rounds before giving up */
#define RETRY_MIN_S      60
#define LEASE_MAX_S      (7 * 24 * 3600)   /* longer leases are renewed as if this long (tick math) */
#define LEASE_FOREVER    0xFFFFFFFFu

/* QEMU user networking (SLIRP): what eth0 gets when nobody answers. */
#define FALLBACK_ADDR    IPV4(10, 0, 2, 15)
#define FALLBACK_MASK    IPV4(255, 255, 255, 0)
#define FALLBACK_GATEWAY IPV4(10, 0, 2, 2)
#define FALLBACK_DNS     IPV4(10, 0, 2, 3)

#define RESOLV_CONF      "/etc/resolv.conf"

/* What a server said. */
typedef struct
{
    int type;
    uint32_t yiaddr;
    uint32_t server;
    uint32_t netmask;
    uint32_t router;
    uint32_t dns[DHCP_DNS_MAX];
    uint32_t dns_count;
    uint32_t lease;
    uint32_t t1;
    uint32_t t2;
} reply_t;

/*
 * One client per Ethernet interface (slot = the interface's index), each
 * with its own thread and its own socket on UDP port 68, tied to that
 * interface. start/stop set `enabled` and bump gen; the thread notices a
 * new gen at its next wait and starts over (or goes idle). Applying an
 * address happens under `lock` with gen checked, so an address the user
 * just set by hand is never overwritten.
 */
typedef struct
{
    netdev_t *dev;                  /* 0 = slot never used */
    process_t *thread;
    socket_t *sock;                 /* UDP port 68 on dev: everything servers send us */
    wait_queue_t wake;
    uint32_t gen;
    int enabled;
    int state;
    int renew_now;

    reply_t lease;                  /* the current one (BOUND and later) */
    uint32_t bound_tick;            /* when it started */

    uint32_t dns[DHCP_DNS_MAX];     /* name servers it got (its part of resolv.conf) */
    uint32_t dns_count;
    int dns_fallback;

    uint8_t rx_buf[1500];
} client_t;

static client_t clients[NETDEV_MAX];
static kmutex_t lock = KMUTEX_INIT;
static kmutex_t resolv_lock = KMUTEX_INIT;
static dhcp_stats_t stats;
static uint32_t xid_seed;

static void count(uint32_t *counter)
{
    uint32_t flags = irq_save();
    (*counter)++;
    irq_restore(flags);
}

static void print_addr(const char *label, uint32_t a)
{
    klog("%s%u.%u.%u.%u", label, a >> 24, (a >> 16) & 0xFF, (a >> 8) & 0xFF, a & 0xFF);
}

const char *dhcp_state_name(int state)
{
    switch (state)
    {
        case DHCP_SELECTING:  return "selecting";
        case DHCP_REQUESTING: return "requesting";
        case DHCP_BOUND:      return "bound";
        case DHCP_RENEWING:   return "renewing";
        case DHCP_REBINDING:  return "rebinding";
        case DHCP_FALLBACK:   return "fallback";
        default:              return "off";
    }
}

static int cancelled(client_t *c, uint32_t gen)
{
    return c->gen != gen;
}

/* Wakes the thread out of a socket wait (start, stop, renew). */
static void poke(client_t *c)
{
    wait_queue_wake_all(&c->wake);

    if (c->sock)
        sock_set_error(c->sock, -EINTR);
}

/* A transaction id nobody else is likely to use (xorshift over ticks and the MAC). */
static uint32_t new_xid(const netdev_t *dev)
{
    uint32_t x = xid_seed ^ pit_get_ticks() ^ get_be32(dev->mac + 2);

    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    xid_seed = x;

    return x ? x : 1;
}

/* ---- Sending ---- */

static uint8_t *put_option(uint8_t *p, uint8_t code, uint8_t len, const void *data)
{
    p[0] = code;
    p[1] = len;
    memcpy(p + 2, data, len);
    return p + 2 + len;
}

static uint8_t *put_option_addr(uint8_t *p, uint8_t code, uint32_t addr)
{
    uint8_t b[4];

    put_be32(b, addr);
    return put_option(p, code, 4, b);
}

/*
 * Sends a DISCOVER or REQUEST. ciaddr is our address while renewing or
 * rebinding (0 before we have one; it is also the IP source). requested
 * and server go in options 50/54 when nonzero. dst is the server
 * (renewing) or 255.255.255.255.
 */
static int send_msg(netdev_t *dev, int type, uint32_t xid, uint16_t secs, uint32_t ciaddr,
                    uint32_t requested, uint32_t server, uint32_t dst)
{
    netbuf_t *nb = netbuf_alloc();

    if (!nb)
        return -ENOMEM;

    uint8_t *m = netbuf_put(nb, DHCP_SEND_LEN);

    memset(m, 0, DHCP_SEND_LEN);
    m[0] = BOOTREQUEST;
    m[1] = HTYPE_ETHERNET;
    m[2] = 6;                           /* hardware address length */
    put_be32(m + 4, xid);
    put_be16(m + 8, secs);
    put_be32(m + 12, ciaddr);
    memcpy(m + 28, dev->mac, 6);        /* chaddr */
    put_be32(m + 236, DHCP_MAGIC);

    uint8_t *p = m + DHCP_OPTIONS;
    uint8_t msg_type = (uint8_t)type;
    uint8_t client_id[7] = { HTYPE_ETHERNET };
    static const uint8_t params[] =
    {
        OPT_SUBNET_MASK, OPT_ROUTER, OPT_DNS, OPT_LEASE_TIME,
        OPT_SERVER_ID, OPT_RENEWAL_T1, OPT_REBINDING_T2
    };
    uint8_t max_size[2];

    memcpy(client_id + 1, dev->mac, 6);
    put_be16(max_size, 1472);           /* a UDP payload in one Ethernet frame */

    p = put_option(p, OPT_MSG_TYPE, 1, &msg_type);
    p = put_option(p, OPT_CLIENT_ID, sizeof(client_id), client_id);

    if (requested)
        p = put_option_addr(p, OPT_REQUESTED_IP, requested);

    if (server)
        p = put_option_addr(p, OPT_SERVER_ID, server);

    p = put_option(p, OPT_PARAM_LIST, sizeof(params), params);
    p = put_option(p, OPT_MAX_SIZE, 2, max_size);
    p = put_option(p, OPT_HOSTNAME, 6, "roxyos");
    *p = OPT_END;

    if (type == DHCPDISCOVER)
        count(&stats.discovers);
    else
        count(&stats.requests);

    udp_push_header(nb, ciaddr, DHCP_CLIENT_PORT, dst, DHCP_SERVER_PORT);

    /* Broadcasts leave through dev itself: before we have an address there is no route. */
    if (dst == IPV4_BROADCAST)
        return ipv4_output_dev(dev, ciaddr, dst, IPPROTO_UDP, nb);

    return ipv4_output(ciaddr, dst, IPPROTO_UDP, 0, nb);
}

/* ---- Receiving ---- */

/* A mask of contiguous ones (or 0 if not). */
static int mask_ok(uint32_t mask)
{
    uint32_t inv = ~mask;

    return mask && (inv & (inv + 1)) == 0;
}

/* The classful mask for addr, for a server that sends none. */
static uint32_t default_mask(uint32_t addr)
{
    if ((addr >> 31) == 0)
        return IPV4(255, 0, 0, 0);

    if ((addr >> 30) == 2)
        return IPV4(255, 255, 0, 0);

    return IPV4(255, 255, 255, 0);
}

/* Checks a server's message is a reply to our xid and reads its options. Returns 0 or -1. */
static int parse(const netdev_t *dev, const uint8_t *m, uint32_t len, uint32_t xid, reply_t *r)
{
    if (len < DHCP_OPTIONS || m[0] != BOOTREPLY || m[1] != HTYPE_ETHERNET || m[2] != 6 ||
        get_be32(m + 4) != xid || memcmp(m + 28, dev->mac, 6) != 0 ||
        get_be32(m + 236) != DHCP_MAGIC)
        return -1;

    memset(r, 0, sizeof(*r));
    r->yiaddr = get_be32(m + 16);

    const uint8_t *p = m + DHCP_OPTIONS;
    const uint8_t *end = m + len;

    while (p < end && *p != OPT_END)
    {
        if (*p == OPT_PAD)
        {
            p++;
            continue;
        }

        if (p + 2 > end || p + 2 + p[1] > end)
            return -1;

        uint8_t code = p[0];
        uint8_t n = p[1];
        const uint8_t *v = p + 2;

        switch (code)
        {
            case OPT_MSG_TYPE:
                if (n >= 1)
                    r->type = v[0];
                break;

            case OPT_SUBNET_MASK:
                if (n >= 4)
                    r->netmask = get_be32(v);
                break;

            case OPT_ROUTER:
                if (n >= 4)
                    r->router = get_be32(v);
                break;

            case OPT_DNS:
                for (uint32_t i = 0; i + 4 <= n && r->dns_count < DHCP_DNS_MAX; i += 4)
                    r->dns[r->dns_count++] = get_be32(v + i);
                break;

            case OPT_SERVER_ID:
                if (n >= 4)
                    r->server = get_be32(v);
                break;

            case OPT_LEASE_TIME:
                if (n >= 4)
                    r->lease = get_be32(v);
                break;

            case OPT_RENEWAL_T1:
                if (n >= 4)
                    r->t1 = get_be32(v);
                break;

            case OPT_REBINDING_T2:
                if (n >= 4)
                    r->t2 = get_be32(v);
                break;
        }

        p += 2 + n;
    }

    if (r->type == 0)
        return -1;

    if (r->type == DHCPNAK)
        return 0;

    /* An offer or ack must give an address we could use. */
    uint32_t a = r->yiaddr;

    if (a == 0 || a == IPV4_BROADCAST || (a >> 24) == 127 || (a >> 28) >= 14)
        return -1;

    if (!mask_ok(r->netmask))
        r->netmask = default_mask(a);

    /* A router outside our subnet could not be reached. */
    if (r->router && ((r->router & r->netmask) != (a & r->netmask) || r->router == a))
        r->router = 0;

    if (r->lease == 0)
        r->lease = 3600;

    return 0;
}

/*
 * Waits until deadline (ticks) for a reply to xid of type want_a or
 * want_b (-1: none, just wait). Returns 1 with *r filled, 0 at the
 * deadline or when asked to renew, -1 if start/stop cancelled the run.
 */
static int wait_reply(client_t *c, uint32_t gen, uint32_t xid, int want_a, int want_b,
                      uint32_t deadline, reply_t *r)
{
    for (;;)
    {
        if (cancelled(c, gen))
            return -1;

        int32_t left = (int32_t)(deadline - pit_get_ticks());

        if (left <= 0)
            return 0;

        uint32_t from;
        uint16_t port;

        c->sock->rcv_timeout = (uint32_t)left;

        int n = sock_recvfrom(c->sock, c->rx_buf, sizeof(c->rx_buf), 0, &from, &port);

        if (n < 0)
        {
            /* -EAGAIN: the deadline; -EINTR: poked (cancel or renew). */
            if (n == -EINTR && c->renew_now && !cancelled(c, gen))
                return 0;

            continue;
        }

        if (port != DHCP_SERVER_PORT || parse(c->dev, c->rx_buf, (uint32_t)n, xid, r) != 0)
        {
            count(&stats.bad);
            continue;
        }

        if (r->type == DHCPOFFER)
            count(&stats.offers);
        else if (r->type == DHCPACK)
            count(&stats.acks);
        else if (r->type == DHCPNAK)
            count(&stats.naks);

        if (r->type == want_a || r->type == want_b)
            return 1;
    }
}

/* ---- Applying ---- */

/* Configures dev unless the run was cancelled. Returns 0, or -1 if cancelled. */
static int apply(client_t *c, uint32_t gen, uint32_t addr, uint32_t mask, uint32_t gw)
{
    netdev_t *dev = c->dev;

    kmutex_lock(&lock);

    if (cancelled(c, gen))
    {
        kmutex_unlock(&lock);
        return -1;
    }

    if (dev->ipv4_addr != addr || dev->ipv4_netmask != mask || dev->ipv4_gateway != gw)
        netdev_set_ipv4(dev, addr, mask, gw);

    kmutex_unlock(&lock);
    return 0;
}

/* Appends s to buf (size 256) at *len. */
static void append(char *buf, uint32_t *len, const char *s)
{
    while (*s && *len < 255)
        buf[(*len)++] = *s++;

    buf[*len] = '\0';
}

static void append_dec(char *buf, uint32_t *len, uint32_t v)
{
    char digits[11];
    int n = 0;

    do
    {
        digits[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);

    char s[12];

    for (int i = 0; i < n; i++)
        s[i] = digits[n - 1 - i];

    s[n] = '\0';
    append(buf, len, s);
}

/*
 * Rewrites /etc/resolv.conf from every interface's name servers (in
 * interface order, without repeats, at most DHCP_DNS_MAX), unless it
 * already says exactly that. Nothing is written while no interface has any.
 */
static void update_resolv_conf(void)
{
    uint32_t dns[DHCP_DNS_MAX];
    uint32_t n = 0;
    char text[256];
    uint32_t len = 0;

    kmutex_lock(&resolv_lock);

    append(text, &len, "# Written by the kernel DHCP client (");

    for (int i = 0; i < NETDEV_MAX; i++)
    {
        client_t *c = &clients[i];

        if (!c->dev || !c->dns_count)
            continue;

        append(text, &len, n ? ", " : "");
        append(text, &len, c->dev->name);
        append(text, &len, c->dns_fallback ? " fallback" : "");

        for (uint32_t k = 0; k < c->dns_count && n < DHCP_DNS_MAX; k++)
        {
            int seen = 0;

            for (uint32_t m = 0; m < n; m++)
                seen |= dns[m] == c->dns[k];

            if (!seen)
                dns[n++] = c->dns[k];
        }
    }

    append(text, &len, ")\n");

    if (n == 0)
    {
        kmutex_unlock(&resolv_lock);
        return;
    }

    for (uint32_t i = 0; i < n; i++)
    {
        append(text, &len, "nameserver ");

        for (int b = 3; b >= 0; b--)
        {
            append_dec(text, &len, (dns[i] >> (b * 8)) & 0xFF);
            append(text, &len, b ? "." : "\n");
        }
    }

    uint8_t *old;
    uint32_t old_len;
    int same = 0;

    if (vfs_read_all(RESOLV_CONF, &old, &old_len) == 0)
    {
        same = old_len == len && memcmp(old, text, len) == 0;
        kfree(old);
    }

    if (!same)
    {
        vfs_mkdir("/etc");      /* fails harmlessly if it exists */

        file_t *f = file_open(RESOLV_CONF, O_WRONLY | O_CREAT | O_TRUNC);

        if (!f)
        {
            klog("[dhcp] cannot write " RESOLV_CONF "\n");
        }
        else
        {
            if (file_write(f, text, len) != (int)len)
                klog("[dhcp] writing " RESOLV_CONF " failed\n");

            file_close(f);
        }
    }

    kmutex_unlock(&resolv_lock);
}

/* Sets c's part of resolv.conf and rewrites the file. */
static void set_dns(client_t *c, const uint32_t *dns, uint32_t n, int fallback)
{
    if (n > DHCP_DNS_MAX)
        n = DHCP_DNS_MAX;

    for (uint32_t i = 0; i < n; i++)
        c->dns[i] = dns[i];

    c->dns_count = n;
    c->dns_fallback = fallback;
    update_resolv_conf();
}

static void log_lease(const netdev_t *dev, const reply_t *r)
{
    klog("[dhcp] %s: ", dev->name);
    print_addr("", r->yiaddr);
    print_addr(" netmask ", r->netmask);

    if (r->router)
        print_addr(" gateway ", r->router);

    for (uint32_t i = 0; i < r->dns_count; i++)
        print_addr(" dns ", r->dns[i]);

    print_addr(" from ", r->server);

    if (r->lease == LEASE_FOREVER)
        klog(", lease forever\n");
    else
        klog(", lease %us\n", r->lease);
}

/* Starts using an acknowledged lease. Returns 0, or -1 if cancelled. */
static int bind_lease(client_t *c, uint32_t gen, const reply_t *ack, uint32_t started)
{
    netdev_t *dev = c->dev;
    reply_t r = *ack;

    if (r.lease != LEASE_FOREVER)
    {
        uint32_t lease = r.lease > LEASE_MAX_S ? LEASE_MAX_S : r.lease;

        /* RFC 2131 4.4.5 defaults: T1 = 0.5, T2 = 0.875 of the lease. */
        if (r.t2 == 0 || r.t2 > lease)
            r.t2 = lease - lease / 8;

        if (r.t1 == 0 || r.t1 > r.t2)
            r.t1 = lease / 2;

        r.lease = lease;
    }

    if (apply(c, gen, r.yiaddr, r.netmask, r.router) != 0)
        return -1;

    uint32_t flags = irq_save();
    c->lease = r;
    c->bound_tick = started;
    c->state = DHCP_BOUND;
    irq_restore(flags);

    log_lease(dev, ack);

    if (r.dns_count)
        set_dns(c, r.dns, r.dns_count, 0);

    return 0;
}

/* ---- The client ---- */

/*
 * SELECTING then REQUESTING: broadcasts DISCOVERs, takes the first
 * offer, asks for it. Returns 1 with *ack filled, 0 if no server agreed,
 * -1 if cancelled. *started = when the accepted request went out.
 */
static int acquire(client_t *c, uint32_t gen, reply_t *ack, uint32_t *started)
{
    netdev_t *dev = c->dev;
    uint32_t begin = pit_get_ticks();

    for (int round = 0; round < ROUNDS; round++)
    {
        uint32_t xid = new_xid(dev);
        reply_t offer;
        int r = 0;

        c->state = DHCP_SELECTING;

        for (int t = 0; t < TRIES && r == 0; t++)
        {
            uint16_t secs = (uint16_t)((pit_get_ticks() - begin) / PIT_HZ);

            /* Ask for the address we have (after a restart, or a reboot with one set). */
            send_msg(dev, DHCPDISCOVER, xid, secs, 0, dev->ipv4_addr, 0, IPV4_BROADCAST);

            r = wait_reply(c, gen, xid, DHCPOFFER, -1,
                           pit_get_ticks() + ms_to_ticks(FIRST_WAIT_MS << t), &offer);

            if (r < 0)
                return -1;
        }

        if (r == 0)
            return 0;                   /* nobody offered anything */

        c->state = DHCP_REQUESTING;
        r = 0;

        for (int t = 0; t < TRIES && r == 0; t++)
        {
            uint16_t secs = (uint16_t)((pit_get_ticks() - begin) / PIT_HZ);

            *started = pit_get_ticks();
            send_msg(dev, DHCPREQUEST, xid, secs, 0, offer.yiaddr, offer.server, IPV4_BROADCAST);

            r = wait_reply(c, gen, xid, DHCPACK, DHCPNAK,
                           pit_get_ticks() + ms_to_ticks(FIRST_WAIT_MS << t), ack);

            if (r < 0)
                return -1;
        }

        if (r == 1 && ack->type == DHCPACK)
            return 1;

        klog("[dhcp] %s: %s, starting over\n", dev->name,
             r == 1 ? "request refused (NAK)" : "no answer to the request");
    }

    return 0;
}

/*
 * BOUND -> RENEWING -> REBINDING until the lease is lost. Returns 0 when
 * it expires or a server refuses it, -1 if cancelled.
 */
static int keep_lease(client_t *c, uint32_t gen)
{
    netdev_t *dev = c->dev;

    for (;;)
    {
        reply_t cur = c->lease;
        uint32_t base = c->bound_tick;

        if (cur.lease == LEASE_FOREVER)
        {
            /* Nothing to renew: sleep until start/stop. */
            while (wait_reply(c, gen, 0, -1, -1, pit_get_ticks() + 3600 * PIT_HZ, &cur) >= 0)
                ;
            return -1;
        }

        uint32_t t1 = base + cur.t1 * PIT_HZ;
        uint32_t t2 = base + cur.t2 * PIT_HZ;
        uint32_t end = base + cur.lease * PIT_HZ;

        /* BOUND: until T1, or until "net dhcp renew". */
        while ((int32_t)(t1 - pit_get_ticks()) > 0 && !c->renew_now)
        {
            if (wait_reply(c, gen, 0, -1, -1, t1, &cur) < 0)
                return -1;
        }

        if (c->renew_now)
        {
            c->renew_now = 0;
            t1 = pit_get_ticks();

            /* A forced renew counts the time left from now, so it gets its full tries. */
            if ((int32_t)(t2 - t1) < RETRY_MIN_S * PIT_HZ)
                t2 = t1 + RETRY_MIN_S * PIT_HZ;

            if ((int32_t)(end - t2) < 0)
                end = t2;
        }

        uint32_t xid = new_xid(dev);
        reply_t ack;
        int r = 0;

        /* RENEWING until T2 (unicast to our server), then REBINDING until the end (broadcast). */
        while (r == 0 && (int32_t)(end - pit_get_ticks()) > 0)
        {
            uint32_t now = pit_get_ticks();
            int rebinding = (int32_t)(t2 - now) <= 0;
            uint32_t limit = rebinding ? end : t2;
            uint32_t wait = (limit - now) / 2;

            if (wait < RETRY_MIN_S * PIT_HZ)
                wait = RETRY_MIN_S * PIT_HZ;

            if ((int32_t)(limit - (now + wait)) < 0)
                wait = limit - now;

            c->state = rebinding ? DHCP_REBINDING : DHCP_RENEWING;

            uint32_t sent = pit_get_ticks();

            send_msg(dev, DHCPREQUEST, xid, 0, cur.yiaddr, 0, 0,
                     rebinding || !cur.server ? IPV4_BROADCAST : cur.server);

            r = wait_reply(c, gen, xid, DHCPACK, DHCPNAK, now + wait, &ack);

            if (r < 0)
                return -1;

            if (r == 1 && ack.type == DHCPACK)
            {
                /* A renewal that changes the address is a new lease all the same. */
                if (bind_lease(c, gen, &ack, sent) != 0)
                    return -1;
                break;
            }

            if (r == 1)
            {
                klog("[dhcp] %s: lease refused (NAK)\n", dev->name);
                return 0;
            }
        }

        if (r == 0)
        {
            klog("[dhcp] %s: lease expired\n", dev->name);
            return 0;
        }
    }
}

/* The first Ethernet interface: the one QEMU's fixed setup is for. */
static int first_ethernet(const netdev_t *dev)
{
    for (int i = 0; i < netdev_count(); i++)
    {
        netdev_t *d = netdev_get(i);

        if (d->type == NETDEV_ETHERNET)
            return d == dev;
    }

    return 0;
}

/*
 * No server: QEMU's fixed setup, if this is the first Ethernet interface
 * and it has no address of its own. Others keep what they have.
 */
static void fall_back(client_t *c, uint32_t gen)
{
    netdev_t *dev = c->dev;

    if (dev->ipv4_addr || !first_ethernet(dev))
    {
        klog("[dhcp] %s: no DHCP server answered, keeping the current address\n", dev->name);
        c->state = dev->ipv4_addr == FALLBACK_ADDR && dev->ipv4_netmask == FALLBACK_MASK
                   ? DHCP_FALLBACK : DHCP_OFF;
        return;
    }

    if (apply(c, gen, FALLBACK_ADDR, FALLBACK_MASK, FALLBACK_GATEWAY) != 0)
        return;

    uint32_t dns = FALLBACK_DNS;

    c->state = DHCP_FALLBACK;
    klog("[dhcp] %s: no DHCP server answered, using the static fallback\n", dev->name);
    set_dns(c, &dns, 1, 1);
}

static void run(client_t *c, uint32_t gen)
{
    for (;;)
    {
        reply_t ack;
        uint32_t started = 0;
        int r = acquire(c, gen, &ack, &started);

        if (r < 0)
            return;

        if (r == 0)
        {
            fall_back(c, gen);
            return;
        }

        if (bind_lease(c, gen, &ack, started) != 0 || keep_lease(c, gen) != 0)
            return;

        /* The lease is gone: stop using the address and its name servers, then look again. */
        set_dns(c, 0, 0, 0);

        if (apply(c, gen, 0, 0, 0) != 0)
            return;
    }
}

/* The thread of one client: it finds its slot by its own process. */
static void dhcp_task(void)
{
    client_t *c = 0;

    for (int i = 0; i < NETDEV_MAX && !c; i++)
    {
        if (clients[i].thread == process_current())
            c = &clients[i];
    }

    socket_t *so = 0;
    int err = c ? sock_create(AF_INET, SOCK_DGRAM, IPPROTO_UDP, &so) : -EINVAL;

    if (err == 0)
    {
        so->bound_dev = c->dev;
        err = sock_bind(so, 0, DHCP_CLIENT_PORT);
    }

    if (err)
    {
        klog("[dhcp] %s: cannot open UDP port %u (%d)\n", c ? c->dev->name : "?",
             DHCP_CLIENT_PORT, err);

        if (so)
            sock_close(so);

        if (c)
            c->thread = 0;

        process_exit(1);
    }

    c->sock = so;

    uint32_t done = 0;              /* the gen we last ran (or stopped) for */

    for (;;)
    {
        uint32_t flags = irq_save();

        while (c->gen == done)
            wait_queue_sleep(&c->wake, 0);

        uint32_t gen = c->gen;
        int enabled = c->enabled;

        irq_restore(flags);

        /* A stale wake-up (from a poke while idle) must not cancel the next wait. */
        so->error = 0;

        if (enabled)
            run(c, gen);

        done = gen;
    }
}

int dhcp_start(netdev_t *dev)
{
    if (dev->type != NETDEV_ETHERNET || dev->index < 0 || dev->index >= NETDEV_MAX)
        return -EOPNOTSUPP;

    client_t *c = &clients[dev->index];

    kmutex_lock(&lock);

    if (!c->thread)
    {
        c->dev = dev;
        c->thread = process_create_kernel(dhcp_task);

        if (!c->thread)
        {
            kmutex_unlock(&lock);
            klog("[dhcp] %s: cannot start a thread\n", dev->name);
            return -ENOMEM;
        }

        process_set_name(c->thread, "dhcp");
        scheduler_add(c->thread);
    }

    c->enabled = 1;
    c->gen++;
    c->state = DHCP_SELECTING;
    c->renew_now = 0;
    memset(&c->lease, 0, sizeof(c->lease));

    kmutex_unlock(&lock);

    klog("[dhcp] %s: starting\n", dev->name);
    poke(c);
    return 0;
}

void dhcp_stop(netdev_t *dev)
{
    if (dev->index < 0 || dev->index >= NETDEV_MAX)
        return;

    client_t *c = &clients[dev->index];

    kmutex_lock(&lock);

    int was = c->dev == dev && c->enabled;

    if (was)
    {
        c->enabled = 0;
        c->gen++;
        c->state = DHCP_OFF;
    }

    kmutex_unlock(&lock);

    if (was)
    {
        klog("[dhcp] %s: stopped (address set by hand)\n", dev->name);
        poke(c);

        /* Its name servers no longer apply. */
        if (c->dns_count)
            set_dns(c, 0, 0, 0);
    }
}

int dhcp_renew(netdev_t *dev)
{
    int renewed = 0;

    for (int i = 0; i < NETDEV_MAX; i++)
    {
        client_t *c = &clients[i];

        if (!c->dev || (dev && c->dev != dev) || c->state != DHCP_BOUND)
            continue;

        c->renew_now = 1;
        poke(c);
        renewed++;
    }

    return renewed ? 0 : -EINVAL;
}

static int has_lease(int state)
{
    return state == DHCP_BOUND || state == DHCP_RENEWING || state == DHCP_REBINDING;
}

int dhcp_get_info(const netdev_t *dev, dhcp_info_t *out)
{
    memset(out, 0, sizeof(*out));

    if (dev->index < 0 || dev->index >= NETDEV_MAX || clients[dev->index].dev != dev)
        return -1;

    client_t *c = &clients[dev->index];
    uint32_t flags = irq_save();

    out->state = c->state;
    memcpy(out->ifname, dev->name, NETDEV_NAME_MAX);

    if (has_lease(c->state))
    {
        const reply_t *r = &c->lease;
        uint32_t elapsed = (pit_get_ticks() - c->bound_tick) / PIT_HZ;

        out->addr = r->yiaddr;
        out->netmask = r->netmask;
        out->router = r->router;
        out->server = r->server;
        out->dns_count = r->dns_count;
        memcpy(out->dns, r->dns, sizeof(out->dns));
        out->lease = r->lease;

        if (r->lease == LEASE_FOREVER)
        {
            out->lease_left = LEASE_FOREVER;
        }
        else
        {
            out->lease_left = elapsed < r->lease ? r->lease - elapsed : 0;
            out->renew_left = elapsed < r->t1 ? r->t1 - elapsed : 0;
        }
    }

    irq_restore(flags);
    return 0;
}

uint32_t dhcp_lease_left(const netdev_t *dev)
{
    dhcp_info_t info;

    if (dhcp_get_info(dev, &info) != 0)
        return 0;

    if (!has_lease(info.state) || dev->ipv4_addr != info.addr)
        return 0;

    return info.lease_left ? info.lease_left : 1;
}

void dhcp_get_stats(dhcp_stats_t *out)
{
    uint32_t flags = irq_save();
    *out = stats;
    irq_restore(flags);
}

void dhcp_init(void)
{
    /* Threads are made by dhcp_start, one per interface that uses DHCP. */
}
