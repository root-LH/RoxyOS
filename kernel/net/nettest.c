#include "../include/net/net.h"
#include "../include/net/byteorder.h"
#include "../include/net/checksum.h"
#include "../include/net/netbuf.h"
#include "../include/net/ethernet.h"
#include "../include/net/arp.h"
#include "../include/net/ipv4.h"
#include "../include/net/icmp.h"
#include "../include/uapi/abi.h"
#include "../include/ktimer.h"
#include "../include/memory.h"
#include "../include/paging.h"
#include "../include/irq.h"
#include "../include/pit.h"
#include "../include/process.h"
#include "../include/string.h"
#include "../include/printk.h"

/*
 * Self test for the network groundwork (ROADMAP N0), run from the
 * kernel shell with "net test". It sleeps, so it must run in a thread.
 */

static int failures;

static void check(int ok, const char *what)
{
    kprintf("  %s  %s\n", ok ? "ok  " : "FAIL", what);

    if (!ok)
        failures++;
}

static void test_byteorder(void)
{
    uint8_t b[4];
    uint16_t s = htons(0x1234);
    uint8_t *sp = (uint8_t *)&s;

    put_be32(b, 0x0A000215);

    check(sp[0] == 0x12 && sp[1] == 0x34 && ntohs(s) == 0x1234 &&
          htonl(0x01020304) == 0x04030201 && b[0] == 10 && b[3] == 0x15 &&
          get_be32(b) == 0x0A000215 && get_be16(b + 2) == 0x0215,
          "byte order (htons/htonl, get/put_be16/32)");
}

static void test_checksum(void)
{
    /* RFC 1071 section 3 example: sum 0xDDF2, checksum 0x220D. */
    static const uint8_t rfc[8] = { 0x00, 0x01, 0xF2, 0x03, 0xF4, 0xF5, 0xF6, 0xF7 };

    /* An IPv4 header (checksum field zeroed); its checksum is 0xB861. */
    uint8_t ip[20] =
    {
        0x45, 0x00, 0x00, 0x73, 0x00, 0x00, 0x40, 0x00, 0x40, 0x11,
        0x00, 0x00, 0xC0, 0xA8, 0x00, 0x01, 0xC0, 0xA8, 0x00, 0xC7
    };

    uint16_t c = inet_checksum(ip, sizeof(ip));
    put_be16(ip + 10, c);

    static const uint8_t odd[3] = { 0x01, 0x02, 0x03 };

    /* Pieces: an even first part plus the rest equals the whole. */
    uint32_t split = inet_csum_add(inet_csum_add(0, rfc, 4), rfc + 4, 4);

    check(inet_checksum(rfc, sizeof(rfc)) == 0x220D &&
          c == 0xB861 && inet_checksum(ip, sizeof(ip)) == 0 &&
          inet_checksum(odd, sizeof(odd)) == (uint16_t)~(0x0102 + 0x0300) &&
          inet_csum_fold(split) == 0x220D,
          "internet checksum (RFC 1071 example, IPv4 header, odd length)");
}

static void test_netbuf(void)
{
    netbuf_t *nb = netbuf_alloc();

    if (!nb)
    {
        check(0, "netbuf_alloc");
        return;
    }

    int ok = nb->len == 0 && netbuf_headroom(nb) == NETBUF_HEADROOM &&
             netbuf_tailroom(nb) == NETBUF_SIZE - NETBUF_HEADROOM;

    uint8_t *payload = netbuf_put(nb, 100);
    memset(payload, 0xAB, 100);

    uint8_t *hdr = netbuf_push(nb, 14);
    ok = ok && hdr && hdr + 14 == payload && nb->len == 114;
    ok = ok && netbuf_push(nb, NETBUF_HEADROOM) == 0;           /* no room left */
    ok = ok && netbuf_put(nb, netbuf_tailroom(nb) + 1) == 0;
    ok = ok && netbuf_pull(nb, 14) == hdr && nb->data == payload;
    ok = ok && netbuf_pull(nb, 101) == 0 && nb->len == 100;

    netbuf_trim(nb, 40);
    ok = ok && nb->len == 40 && payload[39] == 0xAB;

    netbuf_queue_t q = NETBUF_QUEUE_INIT;
    netbuf_t *nb2 = netbuf_alloc();

    netbuf_enqueue(&q, nb);
    netbuf_enqueue(&q, nb2);
    ok = ok && nb2 && q.count == 2 && netbuf_dequeue(&q) == nb && netbuf_dequeue(&q) == nb2 &&
         netbuf_dequeue(&q) == 0 && q.count == 0;

    netbuf_free(nb);
    netbuf_free(nb2);

    check(ok, "netbuf push/pull/put/trim and queue");
}

static void test_dma(void)
{
    uint32_t free_before = pmm_free_frame_count();
    uint32_t phys = 0;
    uint8_t *virt = dma_alloc(3 * PAGE_SIZE, &phys);

    int ok = virt && (phys & 0xFFF) == 0 && phys + 3 * PAGE_SIZE <= KERNEL_PHYS_MAP_SIZE &&
             pmm_free_frame_count() == free_before - 3;

    for (int i = 0; ok && i < 3; i++)
    {
        phys_addr_t pa;

        ok = vmm_get_physaddr(vmm_kernel_directory(), (uintptr_t)virt + i * PAGE_SIZE, &pa) == 0 &&
             pa == phys + i * PAGE_SIZE;
    }

    for (uint32_t i = 0; ok && i < 3 * PAGE_SIZE; i++)
        ok = virt[i] == 0;

    dma_free(virt, 3 * PAGE_SIZE);
    ok = ok && pmm_free_frame_count() == free_before;

    check(ok, "dma_alloc: 3 contiguous zeroed frames, freed again");
}

static volatile int timer_hits;
static volatile uint32_t timer_tick;

static void count_hit(void *arg)
{
    (void)arg;
    timer_hits++;
    timer_tick = pit_get_ticks();
}

static ktimer_t rearm_timer;

static void rearm_hit(void *arg)
{
    (void)arg;

    if (++timer_hits < 3)
        ktimer_start(&rearm_timer, ms_to_ticks(20));
}

static void test_ktimer(void)
{
    ktimer_t t;

    ktimer_init(&t, count_hit, 0);
    timer_hits = 0;

    uint32_t start = pit_get_ticks();
    ktimer_start(&t, ms_to_ticks(50));
    process_sleep(ms_to_ticks(150));

    int ok = timer_hits == 1 && !ktimer_pending(&t) &&
             timer_tick - start >= ms_to_ticks(50) && timer_tick - start <= ms_to_ticks(70);

    check(ok, "ktimer fires once after 50 ms");

    timer_hits = 0;
    ktimer_start(&t, ms_to_ticks(300));
    ktimer_start(&t, ms_to_ticks(50));            /* re-arming moves it */
    process_sleep(ms_to_ticks(100));
    ok = timer_hits == 1;

    ktimer_start(&t, ms_to_ticks(200));
    ok = ok && ktimer_cancel(&t) == 1 && ktimer_cancel(&t) == 0;
    process_sleep(ms_to_ticks(250));
    ok = ok && timer_hits == 1;

    check(ok, "ktimer re-arm and cancel");

    timer_hits = 0;
    ktimer_init(&rearm_timer, rearm_hit, 0);
    ktimer_start(&rearm_timer, ms_to_ticks(20));
    process_sleep(ms_to_ticks(150));

    check(timer_hits == 3 && !ktimer_pending(&rearm_timer), "ktimer re-armed from its callback");
}

#define LOOP_PACKETS 200

static volatile int loop_received;
static volatile int loop_bad;

static uint32_t loop_len(int seq)
{
    return 4 + (uint32_t)(seq * 37) % 1400;
}

static void loop_input(netdev_t *dev, netbuf_t *nb)
{
    (void)dev;

    int seq = loop_received;

    if (nb->len != loop_len(seq) || (int)get_be32(nb->data) != seq)
        loop_bad++;

    for (uint32_t i = 4; i < nb->len; i++)
    {
        if (nb->data[i] != (uint8_t)(seq + i))
        {
            loop_bad++;
            break;
        }
    }

    loop_received++;
    netbuf_free(nb);
}

static void test_loopback(void)
{
    netdev_t *lo = netdev_find("lo");

    if (!lo || net_register_protocol(ETH_P_LOCAL_EXP, loop_input) != 0)
    {
        check(0, "loopback: lo exists, test protocol registered");
        return;
    }

    netbuf_stats_t before;
    netbuf_get_stats(&before);

    netdev_stats_t lo_before = lo->stats;

    loop_received = 0;
    loop_bad = 0;

    int sent = 0;

    for (int seq = 0; seq < LOOP_PACKETS; seq++)
    {
        netbuf_t *nb = netbuf_alloc();

        if (!nb)
            break;

        uint32_t len = loop_len(seq);
        uint8_t *p = netbuf_put(nb, len);

        put_be32(p, (uint32_t)seq);

        for (uint32_t i = 4; i < len; i++)
            p[i] = (uint8_t)(seq + i);

        nb->protocol = ETH_P_LOCAL_EXP;

        if (netdev_transmit(lo, nb) == 0)
            sent++;

        /* Let netd drain now and then, so the receive queue never overflows. */
        if (seq % 64 == 63)
            process_sleep(ms_to_ticks(10));
    }

    for (int wait = 0; wait < 200 && loop_received < sent; wait++)
        process_sleep(ms_to_ticks(10));

    net_unregister_protocol(ETH_P_LOCAL_EXP);

    netbuf_stats_t after;
    netbuf_get_stats(&after);

    check(sent == LOOP_PACKETS && loop_received == LOOP_PACKETS && loop_bad == 0,
          "loopback: 200 packets (4~1403 bytes) back through netd, in order, intact");

    check(lo->stats.tx_packets - lo_before.tx_packets == LOOP_PACKETS &&
          lo->stats.rx_packets - lo_before.rx_packets == LOOP_PACKETS &&
          lo->stats.rx_dropped == lo_before.rx_dropped &&
          after.in_use == before.in_use,
          "loopback: interface counters, no netbuf leaked");

    /* Too long for the MTU: dropped, not sent. */
    netbuf_t *big = netbuf_alloc();

    if (big)
    {
        netbuf_put(big, lo->mtu + 1);
        check(netdev_transmit(lo, big) == -1 && lo->stats.tx_dropped == lo_before.tx_dropped + 1,
              "loopback: frame over the MTU is dropped");
    }
}

static void test_irq(void)
{
    uint32_t t0 = irq_count(0);

    process_sleep(ms_to_ticks(30));

    check(irq_count(0) - t0 >= 3 && irq_count(14) > 0,
          "irq counters: timer ticking, disk IRQ14 delivered through irq_register");
}

/* An ARP request "who has 10.0.2.2, tell 10.0.2.15" (QEMU user networking's gateway). */
static netbuf_t *arp_request(const netdev_t *dev)
{
    static const uint8_t sender_ip[4] = { 10, 0, 2, 15 };
    static const uint8_t target_ip[4] = { 10, 0, 2, 2 };

    netbuf_t *nb = netbuf_alloc();

    if (!nb)
        return 0;

    uint8_t *f = netbuf_put(nb, 42);

    memset(f, 0xFF, 6);                 /* broadcast */
    memcpy(f + 6, dev->mac, 6);
    put_be16(f + 12, 0x0806);           /* ARP */
    put_be16(f + 14, 1);                /* Ethernet */
    put_be16(f + 16, 0x0800);           /* IPv4 */
    f[18] = 6;
    f[19] = 4;
    put_be16(f + 20, 1);                /* request */
    memcpy(f + 22, dev->mac, 6);
    memcpy(f + 28, sender_ip, 4);
    memset(f + 32, 0, 6);
    memcpy(f + 38, target_ip, 4);

    return nb;
}

#define ARP_BURST 150

static void test_eth0(void)
{
    netdev_t *dev = netdev_find("eth0");

    if (!dev)
    {
        kprintf("  skip  eth0 (no e1000; run QEMU with -device e1000)\n");
        return;
    }

    const uint8_t *m = dev->mac;

    kprintf("        eth0 %s, MAC %02x:%02x:%02x:%02x:%02x:%02x, %u Mb/s\n",
            dev->driver, m[0], m[1], m[2], m[3], m[4], m[5], dev->speed);

    check(dev->type == NETDEV_ETHERNET && (dev->flags & NETDEV_RUNNING) && dev->speed > 0 &&
          !(m[0] & 1) && (m[0] | m[1] | m[2] | m[3] | m[4] | m[5]),
          "eth0: Ethernet, link up, unicast MAC");

    /*
     * The gateway answers every request, so this exercises transmit,
     * the receive interrupt and both rings past their 64 descriptors.
     */
    netdev_stats_t before = dev->stats;
    net_stats_t net_before;
    net_get_stats(&net_before);

    int sent = 0;

    for (int i = 0; i < ARP_BURST; i++)
    {
        netbuf_t *nb = arp_request(dev);

        if (nb && netdev_transmit(dev, nb) == 0)
            sent++;

        if (i % 16 == 15)
            process_sleep(ms_to_ticks(10));
    }

    for (int wait = 0; wait < 300 && dev->stats.rx_packets - before.rx_packets < (uint32_t)sent;
         wait++)
        process_sleep(ms_to_ticks(10));

    process_sleep(ms_to_ticks(50));

    net_stats_t net_after;
    net_get_stats(&net_after);

    uint32_t rx = dev->stats.rx_packets - before.rx_packets;

    kprintf("        sent %d ARP requests, received %u frames\n", sent, rx);

    check(sent == ARP_BURST && dev->stats.tx_packets - before.tx_packets == ARP_BURST &&
          dev->stats.tx_errors == before.tx_errors,
          "eth0: 150 frames transmitted (TX ring wraps)");

    check(rx >= ARP_BURST && dev->stats.rx_errors == before.rx_errors &&
          dev->stats.rx_dropped == before.rx_dropped,
          "eth0: 150 ARP replies received by IRQ (RX ring wraps), no errors or drops");

    check(net_after.processed - net_before.processed >= rx,
          "eth0: received frames handed to netd");
}

/* ---- N2: Ethernet + ARP ---- */

static const uint8_t fake_mac[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x63 };
static const uint8_t other_mac[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x99 };

/* Hands dev a frame as if the card had received it. */
static void inject(netdev_t *dev, const uint8_t *dst, uint16_t ethertype,
                   const void *payload, uint32_t len)
{
    netbuf_t *nb = netbuf_alloc();

    if (!nb)
        return;

    uint8_t *f = netbuf_put(nb, ETH_HLEN + len);

    memcpy(f, dst, 6);
    memcpy(f + 6, fake_mac, 6);
    put_be16(f + 12, ethertype);
    memcpy(f + ETH_HLEN, payload, len);

    netdev_receive(dev, nb);
}

/* An ARP packet from fake_mac. */
static void inject_arp(netdev_t *dev, uint16_t op, uint32_t sender_ip, uint32_t target_ip)
{
    uint8_t a[28];

    put_be16(a, 1);
    put_be16(a + 2, ETH_P_IPV4);
    a[4] = 6;
    a[5] = 4;
    put_be16(a + 6, op);
    memcpy(a + 8, fake_mac, 6);
    put_be32(a + 14, sender_ip);
    memset(a + 18, 0, 6);
    put_be32(a + 24, target_ip);

    inject(dev, op == 1 ? eth_broadcast : dev->mac, ETH_P_ARP, a, sizeof(a));
}

static volatile int exp_frames;

static void exp_input(netdev_t *dev, netbuf_t *nb)
{
    (void)dev;
    exp_frames++;
    netbuf_free(nb);
}

/* Lets netd handle what was just injected. */
static void settle(void)
{
    process_sleep(ms_to_ticks(30));
}

static void test_ethernet(netdev_t *dev)
{
    static const char hello[] = "hello";
    eth_stats_t before, after;

    eth_get_stats(&before);
    exp_frames = 0;
    net_register_protocol(ETH_P_LOCAL_EXP, exp_input);

    inject(dev, dev->mac, ETH_P_LOCAL_EXP, hello, sizeof(hello));
    inject(dev, eth_broadcast, ETH_P_LOCAL_EXP, hello, sizeof(hello));
    inject(dev, other_mac, ETH_P_LOCAL_EXP, hello, sizeof(hello));
    settle();

    net_unregister_protocol(ETH_P_LOCAL_EXP);
    eth_get_stats(&after);

    check(exp_frames == 2 && after.not_for_us == before.not_for_us + 1,
          "ethernet: frames to our MAC and broadcast delivered, another host's dropped");
}

static void test_arp(netdev_t *dev)
{
    const uint32_t gateway = dev->ipv4_gateway;
    const uint32_t fake_ip = IPV4(10, 0, 2, 99);
    const uint32_t nobody = IPV4(10, 0, 2, 77);
    arp_stats_t s0, s1;
    uint8_t mac[6];

    if (!dev->ipv4_addr || !gateway)
    {
        check(0, "arp: eth0 has an address and a gateway");
        return;
    }

    /* Someone asks for our address: answered, and the asker is cached. */
    arp_get_stats(&s0);
    uint32_t tx0 = dev->stats.tx_packets;

    inject_arp(dev, 1, fake_ip, dev->ipv4_addr);
    settle();
    arp_get_stats(&s1);

    check(s1.requests_received == s0.requests_received + 1 &&
          s1.replies_sent == s0.replies_sent + 1 && dev->stats.tx_packets == tx0 + 1 &&
          arp_lookup(dev, fake_ip, mac) == 0 && memcmp(mac, fake_mac, 6) == 0,
          "arp: request for our address answered, sender cached");

    /* Resolve the gateway: the frame waits for the reply, then goes out. */
    arp_flush(dev);
    arp_get_stats(&s0);
    tx0 = dev->stats.tx_packets;

    netbuf_t *nb = netbuf_alloc();
    memcpy(netbuf_put(nb, 6), "hello", 6);

    int queued = arp_output(dev, gateway, ETH_P_LOCAL_EXP, nb) == 0 &&
                 arp_lookup(dev, gateway, mac) == -1;

    for (int i = 0; i < 100 && arp_lookup(dev, gateway, mac) != 0; i++)
        process_sleep(ms_to_ticks(10));

    arp_get_stats(&s1);

    kprintf("        gateway %u.%u.%u.%u is at %02x:%02x:%02x:%02x:%02x:%02x\n",
            gateway >> 24, (gateway >> 16) & 0xFF, (gateway >> 8) & 0xFF, gateway & 0xFF,
            mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    check(queued && arp_lookup(dev, gateway, mac) == 0 &&
          s1.requests_sent == s0.requests_sent + 1 && dev->stats.tx_packets == tx0 + 2,
          "arp: gateway resolved, the waiting frame sent after the reply");

    /* Cached now: no new request. */
    nb = netbuf_alloc();
    memcpy(netbuf_put(nb, 6), "again", 6);
    arp_get_stats(&s0);
    tx0 = dev->stats.tx_packets;

    int sent = arp_output(dev, gateway, ETH_P_LOCAL_EXP, nb) == 0;
    arp_get_stats(&s1);

    check(sent && dev->stats.tx_packets == tx0 + 1 && s1.requests_sent == s0.requests_sent,
          "arp: cached address used without a new request");

    /* Nobody answers: 3 requests, then the waiting frames are dropped. */
    arp_get_stats(&s0);

    for (int i = 0; i < 3; i++)
    {
        nb = netbuf_alloc();
        netbuf_put(nb, 10);
        arp_output(dev, nobody, ETH_P_LOCAL_EXP, nb);
    }

    kprintf("        waiting for %u.%u.%u.%u to time out (%d s)...\n", nobody >> 24,
            (nobody >> 16) & 0xFF, (nobody >> 8) & 0xFF, nobody & 0xFF, ARP_RETRIES + 1);
    process_sleep((ARP_RETRIES + 1) * PIT_HZ + ms_to_ticks(300));
    arp_get_stats(&s1);

    int still_there = 0;
    arp_entry_info_t e;

    int r;

    for (int i = 0; (r = arp_get_entry(i, &e)) >= 0; i++)
    {
        if (r == 1 && e.ip == nobody)
            still_there = 1;
    }

    check(s1.requests_sent - s0.requests_sent == ARP_RETRIES &&
          s1.resolve_failed == s0.resolve_failed + 1 &&
          s1.pending_dropped == s0.pending_dropped + 3 && !still_there,
          "arp: unanswered address retried 3 times, then dropped with its frames");

    /* Another machine claims our address; a malformed packet. */
    arp_get_stats(&s0);
    inject_arp(dev, 1, dev->ipv4_addr, dev->ipv4_addr);

    uint8_t junk[10] = { 0 };
    inject(dev, dev->mac, ETH_P_ARP, junk, sizeof(junk));
    settle();
    arp_get_stats(&s1);

    check(s1.conflicts == s0.conflicts + 1 && s1.bad == s0.bad + 1,
          "arp: address conflict detected, malformed packet rejected");
}

static void test_eth_arp(void)
{
    netdev_t *dev = netdev_find("eth0");

    if (!dev)
    {
        kprintf("  skip  ethernet / arp (no eth0)\n");
        return;
    }

    test_ethernet(dev);
    test_arp(dev);
}

/* ---- N3: IPv4 + ICMP ---- */

static void test_route(void)
{
    netdev_t *dev, *lo = netdev_find("lo"), *eth0 = netdev_find("eth0");
    uint32_t hop;

    int ok = ipv4_route(IPV4(127, 0, 0, 1), &dev, &hop) == 0 && dev == lo &&
             ipv4_route(IPV4(127, 9, 9, 9), &dev, &hop) == 0 && dev == lo;

    if (eth0)
    {
        ok = ok && ipv4_route(eth0->ipv4_addr, &dev, &hop) == 0 && dev == lo &&
             ipv4_route(IPV4(10, 0, 2, 2), &dev, &hop) == 0 && dev == eth0 &&
             hop == IPV4(10, 0, 2, 2) &&
             ipv4_route(IPV4(8, 8, 8, 8), &dev, &hop) == 0 && dev == eth0 &&
             hop == eth0->ipv4_gateway &&
             ipv4_route(IPV4_BROADCAST, &dev, &hop) == 0 && dev == eth0;
    }
    else
    {
        ok = ok && ipv4_route(IPV4(8, 8, 8, 8), &dev, &hop) == -ENETUNREACH;
    }

    check(ok, eth0 ? "ipv4 route: loopback, own address, subnet, default gateway, broadcast"
                   : "ipv4 route: loopback; no route without eth0");
}

static void test_ping_local(void)
{
    icmp_ping_result_t r;

    int ok = icmp_ping(IPV4(127, 0, 0, 1), 1, 56, PIT_HZ, &r) == 0 && r.error_type == 0 &&
             r.from == IPV4(127, 0, 0, 1) && r.bytes == 56 && r.ttl == IPV4_DEFAULT_TTL;

    /* Bigger than the MTU: sent in fragments; bigger than a datagram: refused. */
    ok = ok && icmp_ping(IPV4(127, 0, 0, 1), 2, 4000, PIT_HZ, &r) == 0 && r.bytes == 4000;
    ok = ok && icmp_ping(IPV4(127, 0, 0, 1), 2, IPV4_MAX_PAYLOAD - 7, PIT_HZ, &r) == -EMSGSIZE;

    netdev_t *eth0 = netdev_find("eth0");

    if (eth0)
        ok = ok && icmp_ping(eth0->ipv4_addr, 3, 1000, PIT_HZ, &r) == 0 &&
             r.from == eth0->ipv4_addr && r.bytes == 1000;

    check(ok, "icmp: ping 127.0.0.1 and our own address through loopback, fragmented, too big refused");
}

static void test_ping_gateway(netdev_t *eth0)
{
    icmp_ping_result_t r;
    uint32_t gw = eth0->ipv4_gateway;
    int err = icmp_ping(gw, 4, 56, 2 * PIT_HZ, &r);

    if (!err)
        kprintf("        reply from %u.%u.%u.%u: ttl=%u time=%u ms\n", r.from >> 24,
                (r.from >> 16) & 0xFF, (r.from >> 8) & 0xFF, r.from & 0xFF, r.ttl, r.rtt_ms);

    check(err == 0 && r.error_type == 0 && r.from == gw && r.bytes == 56,
          "icmp: ping the gateway over eth0");
}

/* An IPv4 datagram from 10.0.2.99, as if received on dev. */
static void inject_ip(netdev_t *dev, uint32_t dst, uint8_t protocol, uint16_t frag,
                      const void *payload, uint32_t len, uint32_t padding, int bad_checksum)
{
    uint8_t d[IPV4_HLEN + 128];

    memset(d, 0xEE, sizeof(d));         /* the padding bytes stay 0xEE */
    d[0] = 0x45;
    d[1] = 0;
    put_be16(d + 2, (uint16_t)(IPV4_HLEN + len));
    put_be16(d + 4, 0x1234);
    put_be16(d + 6, frag);
    d[8] = 64;
    d[9] = protocol;
    put_be16(d + 10, 0);
    put_be32(d + 12, IPV4(10, 0, 2, 99));
    put_be32(d + 16, dst);
    put_be16(d + 10, (uint16_t)(inet_checksum(d, IPV4_HLEN) ^ (bad_checksum ? 1 : 0)));
    memcpy(d + IPV4_HLEN, payload, len);

    inject(dev, dev->mac, ETH_P_IPV4, d, IPV4_HLEN + len + padding);
}

/* One fragment from 10.0.2.99: id, flags/offset field, and its slice of the payload. */
static void inject_fragment(netdev_t *dev, uint32_t dst, uint16_t id, uint16_t frag,
                            const uint8_t *data, uint32_t len)
{
    static uint8_t d[IPV4_HLEN + 1480];

    d[0] = 0x45;
    d[1] = 0;
    put_be16(d + 2, (uint16_t)(IPV4_HLEN + len));
    put_be16(d + 4, id);
    put_be16(d + 6, frag);
    d[8] = 64;
    d[9] = IPPROTO_ICMP;
    put_be16(d + 10, 0);
    put_be32(d + 12, IPV4(10, 0, 2, 99));
    put_be32(d + 16, dst);
    put_be16(d + 10, inet_checksum(d, IPV4_HLEN));
    memcpy(d + IPV4_HLEN, data, len);

    inject(dev, dev->mac, ETH_P_IPV4, d, IPV4_HLEN + len);
}

static void make_echo(uint8_t *m, uint32_t payload)
{
    m[0] = ICMP_ECHO_REQUEST;
    m[1] = 0;
    put_be16(m + 2, 0);
    put_be16(m + 4, 0x4242);
    put_be16(m + 6, 1);

    for (uint32_t i = 0; i < payload; i++)
        m[ICMP_HLEN + i] = (uint8_t)i;

    put_be16(m + 2, inet_checksum(m, ICMP_HLEN + payload));
}

/*
 * A 3008-byte echo request in three fragments, last one first and the
 * first one twice: put back together, answered, and the answer (too big
 * for one frame) goes out in three fragments.
 */
static void test_reassembly(netdev_t *dev)
{
    static uint8_t echo[ICMP_HLEN + 3000];
    ipv4_stats_t i0, i1;
    icmp_stats_t c0, c1;
    uint32_t me = dev->ipv4_addr;

    make_echo(echo, 3000);

    ipv4_get_stats(&i0);
    icmp_get_stats(&c0);
    uint32_t tx0 = dev->stats.tx_packets;

    inject_fragment(dev, me, 0x5678, 2960 / 8, echo + 2960, sizeof(echo) - 2960);
    inject_fragment(dev, me, 0x5678, 0x2000 | 0, echo, 1480);
    inject_fragment(dev, me, 0x5678, 0x2000 | 0, echo, 1480);
    settle();
    ipv4_get_stats(&i1);

    check(i1.reassembled == i0.reassembled && i1.fragments == i0.fragments + 3 &&
          dev->stats.tx_packets == tx0,
          "ipv4: fragments with a hole wait");

    inject_fragment(dev, me, 0x5678, 0x2000 | (1480 / 8), echo + 1480, 1480);
    settle();
    ipv4_get_stats(&i1);
    icmp_get_stats(&c1);

    check(i1.reassembled == i0.reassembled + 1 && i1.reass_failed == i0.reass_failed &&
          c1.echo_replies_sent == c0.echo_replies_sent + 1 && c1.bad == c0.bad &&
          i1.fragments_sent == i0.fragments_sent + 3 && dev->stats.tx_packets == tx0 + 3,
          "ipv4: 3008-byte echo reassembled, reply sent in 3 fragments");

    /* A middle fragment whose length is not a multiple of 8 is refused. */
    i0 = i1;
    inject_fragment(dev, me, 0x5679, 0x2000, echo, 100);
    settle();
    ipv4_get_stats(&i1);

    check(i1.reass_failed == i0.reass_failed + 1 && i1.reassembled == i0.reassembled,
          "ipv4: fragment of a bad length dropped");
}

static void test_ipv4_input(netdev_t *dev)
{
    uint8_t echo[ICMP_HLEN + 4];
    ipv4_stats_t i0, i1;
    icmp_stats_t c0, c1;
    uint32_t me = dev->ipv4_addr;
    uint32_t bcast = me | ~dev->ipv4_netmask;

    make_echo(echo, 4);

    /* Make 10.0.2.99 known, so replies to it go out without an ARP request. */
    inject_arp(dev, 1, IPV4(10, 0, 2, 99), me);
    settle();

    ipv4_get_stats(&i0);
    icmp_get_stats(&c0);
    uint32_t tx0 = dev->stats.tx_packets;

    /* Ethernet padding after the datagram must be cut off (or the ICMP checksum fails). */
    inject_ip(dev, me, IPPROTO_ICMP, 0, echo, sizeof(echo), 18, 0);
    settle();
    ipv4_get_stats(&i1);
    icmp_get_stats(&c1);

    check(c1.echo_requests == c0.echo_requests + 1 &&
          c1.echo_replies_sent == c0.echo_replies_sent + 1 && c1.bad == c0.bad &&
          dev->stats.tx_packets == tx0 + 1,
          "icmp: echo request in a padded frame answered");

    i0 = i1;
    c0 = c1;
    tx0 = dev->stats.tx_packets;

    inject_ip(dev, me, IPPROTO_ICMP, 0, echo, sizeof(echo), 0, 1);          /* checksum */
    inject_ip(dev, me, IPPROTO_ICMP, 0x2000, echo, sizeof(echo), 0, 0);     /* MF */
    inject_ip(dev, me, IPPROTO_ICMP, 0x0010, echo, sizeof(echo), 0, 0);     /* offset */
    inject_ip(dev, IPV4(10, 0, 2, 50), IPPROTO_ICMP, 0, echo, sizeof(echo), 0, 0);
    settle();
    ipv4_get_stats(&i1);

    check(i1.bad_checksum == i0.bad_checksum + 1 && i1.fragments == i0.fragments + 2 &&
          i1.not_for_us == i0.not_for_us + 1 && i1.delivered == i0.delivered &&
          dev->stats.tx_packets == tx0,
          "ipv4: bad checksum, fragments and another host's datagram dropped silently");

    /* An unknown protocol gets "protocol unreachable"; a broadcast ping no answer. */
    i0 = i1;
    icmp_get_stats(&c0);
    tx0 = dev->stats.tx_packets;

    inject_ip(dev, me, 253, 0, "data", 4, 0, 0);
    inject_ip(dev, bcast, IPPROTO_ICMP, 0, echo, sizeof(echo), 0, 0);
    settle();
    ipv4_get_stats(&i1);
    icmp_get_stats(&c1);

    check(i1.unknown_protocol == i0.unknown_protocol + 1 &&
          c1.errors_sent == c0.errors_sent + 1 && c1.echo_requests == c0.echo_requests + 1 &&
          c1.echo_replies_sent == c0.echo_replies_sent && dev->stats.tx_packets == tx0 + 1,
          "ipv4: unknown protocol -> ICMP protocol unreachable, broadcast ping ignored");
}

static void test_ipv4_icmp(void)
{
    test_route();
    test_ping_local();

    netdev_t *eth0 = netdev_find("eth0");

    if (!eth0)
    {
        kprintf("  skip  ipv4 over eth0 (no eth0)\n");
        return;
    }

    test_ping_gateway(eth0);
    test_ipv4_input(eth0);
    test_reassembly(eth0);
}

int net_selftest(void)
{
    failures = 0;

    kprintf("network self test (N0~N3)\n");

    test_byteorder();
    test_checksum();
    test_netbuf();
    test_dma();
    test_ktimer();
    test_irq();
    test_loopback();
    test_eth0();
    test_eth_arp();
    test_ipv4_icmp();

    if (failures)
        kprintf("%d test(s) FAILED\n", failures);
    else
        kprintf("all tests passed\n");

    return failures;
}
