#include "../include/net/arp.h"
#include "../include/net/ethernet.h"
#include "../include/net/net.h"
#include "../include/net/byteorder.h"
#include "../include/wait.h"
#include "../include/pit.h"
#include "../include/string.h"
#include "../include/printk.h"

#define ARP_LEN         28          /* IPv4-over-Ethernet ARP payload */
#define ARP_HTYPE_ETH   1
#define ARP_OP_REQUEST  1
#define ARP_OP_REPLY    2

#define TTL_TICKS       (ARP_TTL_SECONDS * PIT_HZ)
#define RETRY_TICKS     PIT_HZ

typedef struct
{
    uint8_t state;
    uint8_t retries;                /* requests sent so far (incomplete) */
    netdev_t *dev;
    uint32_t ip;
    uint8_t mac[ETH_ALEN];
    uint32_t expires;               /* reachable: forget at; incomplete: next request at */
    netbuf_queue_t pending;         /* frames for ip, EtherType in nb->protocol */
} arp_entry_t;

static arp_entry_t cache[ARP_CACHE_SIZE];

/* netd (input, timer) and sending threads both use the cache. */
static kmutex_t arp_lock = KMUTEX_INIT;

static arp_stats_t stats;

static const uint8_t zero_mac[ETH_ALEN];

static int send_arp(netdev_t *dev, uint16_t op, const uint8_t *eth_dst,
                    const uint8_t *target_mac, uint32_t sender_ip, uint32_t target_ip)
{
    netbuf_t *nb = netbuf_alloc();

    if (!nb)
        return -1;

    uint8_t *a = netbuf_put(nb, ARP_LEN);

    put_be16(a + 0, ARP_HTYPE_ETH);
    put_be16(a + 2, ETH_P_IPV4);
    a[4] = ETH_ALEN;
    a[5] = 4;
    put_be16(a + 6, op);
    memcpy(a + 8, dev->mac, ETH_ALEN);
    put_be32(a + 14, sender_ip);
    memcpy(a + 18, target_mac, ETH_ALEN);
    put_be32(a + 24, target_ip);

    if (op == ARP_OP_REQUEST)
        stats.requests_sent++;
    else
        stats.replies_sent++;

    return eth_send(dev, eth_dst, ETH_P_ARP, nb);
}

static void send_request(netdev_t *dev, uint32_t ip)
{
    send_arp(dev, ARP_OP_REQUEST, eth_broadcast, zero_mac, dev->ipv4_addr, ip);
}

void arp_announce(netdev_t *dev)
{
    if (dev->type != NETDEV_ETHERNET || !dev->ipv4_addr)
        return;

    /* Sender and target are both our address: updates everyone's caches. */
    kmutex_lock(&arp_lock);
    send_arp(dev, ARP_OP_REQUEST, eth_broadcast, zero_mac, dev->ipv4_addr, dev->ipv4_addr);
    kmutex_unlock(&arp_lock);
}

static arp_entry_t *find(netdev_t *dev, uint32_t ip)
{
    for (int i = 0; i < ARP_CACHE_SIZE; i++)
    {
        if (cache[i].state != ARP_STATE_FREE && cache[i].dev == dev && cache[i].ip == ip)
            return &cache[i];
    }

    return 0;
}

static void release(arp_entry_t *e)
{
    stats.pending_dropped += e->pending.count;
    netbuf_queue_purge(&e->pending);
    e->state = ARP_STATE_FREE;
}

/* A free slot, or the one that expires soonest (its pending frames are dropped). */
static arp_entry_t *alloc_entry(netdev_t *dev, uint32_t ip)
{
    arp_entry_t *victim = 0;

    for (int i = 0; i < ARP_CACHE_SIZE; i++)
    {
        if (cache[i].state == ARP_STATE_FREE)
        {
            victim = &cache[i];
            break;
        }

        if (!victim || (int32_t)(cache[i].expires - victim->expires) < 0)
            victim = &cache[i];
    }

    if (victim->state != ARP_STATE_FREE)
        release(victim);

    victim->dev = dev;
    victim->ip = ip;
    victim->retries = 0;
    victim->pending.head = victim->pending.tail = 0;
    victim->pending.count = 0;

    return victim;
}

/* ip is at mac: cache it and send whatever was waiting. */
static void resolved(arp_entry_t *e, const uint8_t *mac)
{
    memcpy(e->mac, mac, ETH_ALEN);
    e->state = ARP_STATE_REACHABLE;
    e->expires = pit_get_ticks() + TTL_TICKS;
    e->retries = 0;

    netbuf_t *nb;

    while ((nb = netbuf_dequeue(&e->pending)) != 0)
        eth_send(e->dev, e->mac, nb->protocol, nb);
}

static void arp_input(netdev_t *dev, netbuf_t *nb)
{
    const uint8_t *a = nb->data;

    if (nb->len < ARP_LEN || get_be16(a) != ARP_HTYPE_ETH || get_be16(a + 2) != ETH_P_IPV4 ||
        a[4] != ETH_ALEN || a[5] != 4)
    {
        stats.bad++;
        netbuf_free(nb);
        return;
    }

    uint16_t op = get_be16(a + 6);
    const uint8_t *sha = a + 8;
    uint32_t spa = get_be32(a + 14);
    uint32_t tpa = get_be32(a + 24);

    /* Not configured yet, or our own frame. */
    if (!dev->ipv4_addr || memcmp(sha, dev->mac, ETH_ALEN) == 0)
    {
        netbuf_free(nb);
        return;
    }

    kmutex_lock(&arp_lock);

    if (spa == dev->ipv4_addr)
    {
        stats.conflicts++;
        klog("[arp] %s: %u.%u.%u.%u is also used by %02x:%02x:%02x:%02x:%02x:%02x\n",
             dev->name, spa >> 24, (spa >> 16) & 0xFF, (spa >> 8) & 0xFF, spa & 0xFF,
             sha[0], sha[1], sha[2], sha[3], sha[4], sha[5]);
    }
    else
    {
        /* RFC 826: update the sender if we know it, add it if the packet is for us. */
        arp_entry_t *e = spa ? find(dev, spa) : 0;

        if (e)
            resolved(e, sha);
        else if (spa && tpa == dev->ipv4_addr)
            resolved(alloc_entry(dev, spa), sha);

        if (tpa == dev->ipv4_addr)
        {
            if (op == ARP_OP_REQUEST)
            {
                stats.requests_received++;
                send_arp(dev, ARP_OP_REPLY, sha, sha, dev->ipv4_addr, spa);
            }
            else if (op == ARP_OP_REPLY)
            {
                stats.replies_received++;
            }
        }
    }

    kmutex_unlock(&arp_lock);

    netbuf_free(nb);
}

int arp_output(netdev_t *dev, uint32_t next_hop, uint16_t ethertype, netbuf_t *nb)
{
    /* No link addresses: loopback, and broadcasts. */
    if (dev->type != NETDEV_ETHERNET || next_hop == 0xFFFFFFFF ||
        (dev->ipv4_netmask && next_hop == (dev->ipv4_addr | ~dev->ipv4_netmask)))
        return eth_send(dev, eth_broadcast, ethertype, nb);

    if (!dev->ipv4_addr)
    {
        netbuf_free(nb);
        return -1;
    }

    kmutex_lock(&arp_lock);

    arp_entry_t *e = find(dev, next_hop);

    if (e && e->state == ARP_STATE_REACHABLE)
    {
        uint8_t mac[ETH_ALEN];

        memcpy(mac, e->mac, ETH_ALEN);
        kmutex_unlock(&arp_lock);

        return eth_send(dev, mac, ethertype, nb);
    }

    if (!e)
    {
        e = alloc_entry(dev, next_hop);
        e->state = ARP_STATE_INCOMPLETE;
        e->retries = 1;
        e->expires = pit_get_ticks() + RETRY_TICKS;
        send_request(dev, next_hop);
    }

    if (e->pending.count >= ARP_PENDING_MAX)
    {
        stats.pending_dropped++;
        netbuf_free(netbuf_dequeue(&e->pending));
    }

    nb->protocol = ethertype;
    netbuf_enqueue(&e->pending, nb);

    kmutex_unlock(&arp_lock);

    return 0;
}

int arp_lookup(netdev_t *dev, uint32_t ip, uint8_t mac[6])
{
    int found = -1;

    kmutex_lock(&arp_lock);

    arp_entry_t *e = find(dev, ip);

    if (e && e->state == ARP_STATE_REACHABLE)
    {
        memcpy(mac, e->mac, ETH_ALEN);
        found = 0;
    }

    kmutex_unlock(&arp_lock);

    return found;
}

void arp_timer(void)
{
    uint32_t now = pit_get_ticks();

    kmutex_lock(&arp_lock);

    for (int i = 0; i < ARP_CACHE_SIZE; i++)
    {
        arp_entry_t *e = &cache[i];

        if (e->state == ARP_STATE_FREE || (int32_t)(now - e->expires) < 0)
            continue;

        if (e->state == ARP_STATE_REACHABLE)
        {
            e->state = ARP_STATE_FREE;
            continue;
        }

        if (e->retries >= ARP_RETRIES)
        {
            stats.resolve_failed++;
            release(e);
            continue;
        }

        e->retries++;
        e->expires = now + RETRY_TICKS;
        send_request(e->dev, e->ip);
    }

    kmutex_unlock(&arp_lock);
}

void arp_flush(netdev_t *dev)
{
    kmutex_lock(&arp_lock);

    for (int i = 0; i < ARP_CACHE_SIZE; i++)
    {
        if (cache[i].state != ARP_STATE_FREE && (!dev || cache[i].dev == dev))
            release(&cache[i]);
    }

    kmutex_unlock(&arp_lock);
}

int arp_get_entry(int slot, arp_entry_info_t *out)
{
    if (slot < 0 || slot >= ARP_CACHE_SIZE)
        return -1;

    int used = 0;

    kmutex_lock(&arp_lock);

    arp_entry_t *e = &cache[slot];

    if (e->state != ARP_STATE_FREE)
    {
        int32_t left = (int32_t)(e->expires - pit_get_ticks());

        used = 1;
        memset(out, 0, sizeof(*out));
        out->ip = e->ip;
        memcpy(out->mac, e->mac, ETH_ALEN);
        out->state = e->state;
        memcpy(out->ifname, e->dev->name, NETDEV_NAME_MAX);
        out->seconds_left = e->state == ARP_STATE_REACHABLE && left > 0
                          ? (uint32_t)(left + PIT_HZ - 1) / PIT_HZ : 0;
        out->pending = e->pending.count;
    }

    kmutex_unlock(&arp_lock);

    return used;
}

void arp_get_stats(arp_stats_t *out)
{
    kmutex_lock(&arp_lock);
    *out = stats;
    kmutex_unlock(&arp_lock);
}

void arp_init(void)
{
    net_register_protocol(ETH_P_ARP, arp_input);
}
