#include "../include/net/net.h"
#include "../include/net/byteorder.h"
#include "../include/net/checksum.h"
#include "../include/net/netbuf.h"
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
        uint32_t pa;

        ok = vmm_get_physaddr(vmm_kernel_directory(), (uint32_t)virt + i * PAGE_SIZE, &pa) == 0 &&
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
        ktimer_start(&rearm_timer, 2);
}

static void test_ktimer(void)
{
    ktimer_t t;

    ktimer_init(&t, count_hit, 0);
    timer_hits = 0;

    uint32_t start = pit_get_ticks();
    ktimer_start(&t, 5);
    process_sleep(15);

    int ok = timer_hits == 1 && !ktimer_pending(&t) &&
             timer_tick - start >= 5 && timer_tick - start <= 7;

    check(ok, "ktimer fires once after 5 ticks");

    timer_hits = 0;
    ktimer_start(&t, 30);
    ktimer_start(&t, 5);            /* re-arming moves it */
    process_sleep(10);
    ok = timer_hits == 1;

    ktimer_start(&t, 20);
    ok = ok && ktimer_cancel(&t) == 1 && ktimer_cancel(&t) == 0;
    process_sleep(25);
    ok = ok && timer_hits == 1;

    check(ok, "ktimer re-arm and cancel");

    timer_hits = 0;
    ktimer_init(&rearm_timer, rearm_hit, 0);
    ktimer_start(&rearm_timer, 2);
    process_sleep(15);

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
            process_sleep(1);
    }

    for (int wait = 0; wait < 200 && loop_received < sent; wait++)
        process_sleep(1);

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

    process_sleep(3);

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
            process_sleep(1);
    }

    for (int wait = 0; wait < 300 && dev->stats.rx_packets - before.rx_packets < (uint32_t)sent;
         wait++)
        process_sleep(1);

    process_sleep(5);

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

int net_selftest(void)
{
    failures = 0;

    kprintf("network self test (N0, N1)\n");

    test_byteorder();
    test_checksum();
    test_netbuf();
    test_dma();
    test_ktimer();
    test_irq();
    test_loopback();
    test_eth0();

    if (failures)
        kprintf("%d test(s) FAILED\n", failures);
    else
        kprintf("all tests passed\n");

    return failures;
}
