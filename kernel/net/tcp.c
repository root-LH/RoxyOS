#include "../include/net/tcp.h"
#include "../include/net/socket.h"
#include "../include/net/ipv4.h"
#include "../include/net/icmp.h"
#include "../include/net/net.h"
#include "../include/net/byteorder.h"
#include "../include/net/checksum.h"
#include "../include/uapi/abi.h"
#include "../include/memory.h"
#include "../include/string.h"
#include "../include/cpu.h"
#include "../include/pit.h"
#include "../include/printk.h"
#include "../include/poll.h"

/* Header flags */
#define FIN 0x01
#define SYN 0x02
#define RST 0x04
#define PSH 0x08
#define ACK 0x10

#define OPT_END    0
#define OPT_NOP    1
#define OPT_MSS    2
#define OPT_WSCALE 3

#define WSCALE_MAX 14                   /* RFC 7323 2.3 */

_Static_assert((65535u << TCP_WSCALE) >= TCP_RCVBUF, "TCP_WSCALE too small for TCP_RCVBUF");
_Static_assert(TCP_WSCALE <= WSCALE_MAX, "TCP_WSCALE too large");

/* Sequence number comparisons, modulo 2^32. */
#define SEQ_LT(a, b)  ((int32_t)((a) - (b)) < 0)
#define SEQ_LEQ(a, b) ((int32_t)((a) - (b)) <= 0)
#define SEQ_GT(a, b)  ((int32_t)((a) - (b)) > 0)
#define SEQ_GEQ(a, b) ((int32_t)((a) - (b)) >= 0)

#define MIN(a, b) ((a) < (b) ? (a) : (b))

/*
 * A connection (transmission control block). The send buffer holds the
 * bytes from sbuf_seq on: sent but unacknowledged, then not yet sent. The
 * receive buffer holds what arrived in order and was not read yet (r_len
 * bytes from r_start); data that came out of order already sits further
 * on, where it belongs, and ooo[] says which ranges are there. Both are
 * rings.
 *
 * Ownership: a tcb with a socket (so) lives until the socket is closed.
 * Without one it is either a child of a listener not accepted yet
 * (listener set) or an orphan finishing its close in the background; it
 * is freed when the connection ends.
 */
typedef struct tcb
{
    struct tcb *next;               /* every tcb */
    int state;
    socket_t *so;

    /* LISTEN: children in SYN_RCVD or waiting to be accepted */
    int backlog;
    int children;
    struct tcb *accept_head;
    struct tcb *accept_tail;
    wait_queue_t accept_wait;

    /* a child: its listener (until accepted) and the accept queue link */
    struct tcb *listener;
    struct tcb *accept_next;
    int queued;                     /* in the listener's accept queue */

    uint32_t local_addr, remote_addr;
    uint16_t local_port, remote_port;
    uint16_t mss;                   /* largest segment we send */

    /* Sending */
    uint32_t iss;
    uint32_t snd_una;               /* oldest unacknowledged */
    uint32_t snd_nxt;               /* next to send (moved back to retransmit) */
    uint32_t snd_max;               /* highest ever sent */
    uint32_t snd_wnd;               /* the peer's window */
    uint32_t snd_wl1, snd_wl2;      /* segment seq/ack of the last window update */
    uint8_t *sbuf;
    uint32_t s_start, s_len;
    uint32_t sbuf_seq;              /* sequence number of the first byte in sbuf */
    int fin_queued;                 /* close/shutdown: FIN goes after the buffered data */
    uint32_t fin_seq;
    int wr_shut;
    int recovering;                 /* retransmitting from a hole up to `recover` */
    uint32_t recover;
    int dupacks;
    uint8_t snd_scale;              /* the peer's window scale (0 if not negotiated) */
    uint8_t rcv_scale;              /* ours, TCP_WSCALE if the peer agreed, else 0 */
    int ws_ok;                      /* both sides sent the option */

    /* Receiving */
    uint32_t irs;
    uint32_t rcv_nxt;
    uint32_t rcv_adv;               /* right edge of the window we last advertised */
    uint8_t *rbuf;
    uint32_t r_start, r_len;
    int fin_received;
    int rd_shut;
    int ack_now;                    /* an ACK is owed */
    int opened;                     /* reached ESTABLISHED (so reads end with EOF, writes with EPIPE) */
    struct { uint32_t start, end; } ooo[TCP_OOO_MAX];  /* out-of-order ranges, by sequence number */
    int ooo_count;
    int ooo_fin;                    /* a FIN came out of order, at ooo_fin_seq */
    uint32_t ooo_fin_seq;

    /* Timers (absolute ticks, 0 = off) */
    uint32_t rtx_at;                /* retransmission or zero window probe */
    int rtx_count;
    uint32_t rto_ms;
    uint32_t srtt_ms, rttvar_ms;
    int have_rtt;
    int rtt_timing;                 /* timing one segment (Karn: never a retransmitted one) */
    uint32_t rtt_seq, rtt_start;
    uint32_t end_at;                /* TIME_WAIT over, or an orphan's FIN_WAIT2 given up */

    wait_queue_t rwait;             /* readers */
    wait_queue_t wwait;             /* writers, connect */
} tcb_t;

static tcb_t *tcbs;
static int tcb_count;
static kmutex_t tcp_lock = KMUTEX_INIT;
static uint16_t next_ephemeral = TCP_EPHEMERAL_FIRST;
static uint32_t iss_seed = 0x2545F491;
static tcp_stats_t stats;
static uint32_t drop_every, drop_counter;

extern const sock_proto_t tcp_proto;

const char *tcp_state_name(int state)
{
    static const char *const names[] =
    {
        "CLOSED", "LISTEN", "SYN_SENT", "SYN_RCVD", "ESTABLISHED", "FIN_WAIT1",
        "FIN_WAIT2", "CLOSE_WAIT", "CLOSING", "LAST_ACK", "TIME_WAIT",
    };

    return state >= 0 && state <= TCP_TIME_WAIT ? names[state] : "?";
}

static uint32_t now(void)
{
    return pit_get_ticks();
}

/* Ticks from now; never 0, which means "off". */
static uint32_t deadline_in(uint32_t ms)
{
    uint32_t t = now() + ms_to_ticks(ms);
    return t ? t : 1;
}

static int expired(uint32_t at)
{
    return at && (int32_t)(now() - at) >= 0;
}

/* RFC 6528 would hash the 4-tuple with a secret; a clock plus xorshift is enough here. */
static uint32_t new_iss(void)
{
    uint32_t x = iss_seed ^ (now() * 250u);

    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    iss_seed = x;
    return x;
}

/* Wakes the processes waiting on wq, and poll(). */
static void wake(wait_queue_t *wq)
{
    wait_queue_wake_all(wq);
    poll_wake();
}

static int synchronized(int state)
{
    return state >= TCP_ESTABLISHED;
}

/* States in which we may still send data (our FIN may be queued behind it). */
static int can_send_data(int state)
{
    return state == TCP_ESTABLISHED || state == TCP_CLOSE_WAIT || state == TCP_FIN_WAIT1 ||
           state == TCP_CLOSING || state == TCP_LAST_ACK;
}

static int fin_acked(const tcb_t *t)
{
    return t->fin_queued && SEQ_GT(t->snd_una, t->fin_seq);
}

/* ---- Allocation ---- */

static void tcb_unlink(tcb_t *t)
{
    for (tcb_t **link = &tcbs; *link; link = &(*link)->next)
    {
        if (*link == t)
        {
            *link = t->next;
            tcb_count--;
            return;
        }
    }
}

static void tcb_free(tcb_t *t)
{
    tcb_unlink(t);
    kfree(t->sbuf);
    kfree(t->rbuf);
    kfree(t);
}

static tcb_t *tcb_alloc(void)
{
    /* Full: a connection in TIME_WAIT can go early (it only guards against stray old segments). */
    if (tcb_count >= TCP_MAX_CONN)
    {
        for (tcb_t *t = tcbs; t; t = t->next)
        {
            if (t->state == TCP_TIME_WAIT && !t->so)
            {
                tcb_free(t);
                break;
            }
        }

        if (tcb_count >= TCP_MAX_CONN)
            return 0;
    }

    tcb_t *t = kmalloc(sizeof(tcb_t));

    if (!t)
        return 0;

    memset(t, 0, sizeof(*t));
    t->state = TCP_CLOSED;
    t->rto_ms = TCP_RTO_INITIAL_MS;
    t->mss = TCP_MSS_DEFAULT;
    t->next = tcbs;
    tcbs = t;
    tcb_count++;

    return t;
}

static int alloc_buffers(tcb_t *t)
{
    if (!t->sbuf)
        t->sbuf = kmalloc(TCP_SNDBUF);

    if (!t->rbuf)
        t->rbuf = kmalloc(TCP_RCVBUF);

    return t->sbuf && t->rbuf ? 0 : -ENOMEM;
}

/* Starts a new connection's sequence space and clears what an earlier one left. */
static void init_connection(tcb_t *t)
{
    t->iss = new_iss();
    t->snd_una = t->snd_nxt = t->snd_max = t->iss;
    t->sbuf_seq = t->iss + 1;           /* the SYN takes iss */
    t->s_start = t->s_len = 0;
    t->r_start = t->r_len = 0;
    t->snd_wnd = 0;
    t->fin_queued = t->fin_received = 0;
    t->wr_shut = t->rd_shut = 0;
    t->recovering = 0;
    t->dupacks = 0;
    t->ack_now = 0;
    t->opened = 0;
    t->snd_scale = t->rcv_scale = 0;
    t->ws_ok = 0;
    t->ooo_count = 0;
    t->ooo_fin = 0;
    t->rtx_at = t->end_at = 0;
    t->rtx_count = 0;
    t->rto_ms = TCP_RTO_INITIAL_MS;
    t->have_rtt = 0;
    t->rtt_timing = 0;
}

/* Our MSS for the route to addr: the interface MTU less the IP and TCP headers. */
static uint16_t our_mss(uint32_t remote)
{
    netdev_t *dev;
    uint32_t hop;

    if (ipv4_route(remote, &dev, &hop) != 0)
        return TCP_MSS_DEFAULT;

    return (uint16_t)(dev->mtu - IPV4_HLEN - TCP_HLEN);
}

/* ---- Lookup ---- */

/* The connection a segment belongs to: an exact match, else a listener on the port. */
static tcb_t *lookup(uint32_t laddr, uint16_t lport, uint32_t raddr, uint16_t rport)
{
    tcb_t *listener = 0;

    for (tcb_t *t = tcbs; t; t = t->next)
    {
        if (t->local_port != lport || t->state == TCP_CLOSED)
            continue;

        if (t->state == TCP_LISTEN)
        {
            if (!t->local_addr || t->local_addr == laddr)
                listener = t;
            continue;
        }

        if (t->remote_port == rport && t->remote_addr == raddr && t->local_addr == laddr)
            return t;
    }

    return listener;
}

static int port_used(uint16_t port)
{
    for (tcb_t *t = tcbs; t; t = t->next)
    {
        if (t->local_port == port)
            return 1;
    }

    return 0;
}

static uint16_t pick_ephemeral(void)
{
    uint32_t range = TCP_EPHEMERAL_LAST - TCP_EPHEMERAL_FIRST + 1;

    for (uint32_t i = 0; i < range; i++)
    {
        uint16_t p = next_ephemeral;

        next_ephemeral = p == TCP_EPHEMERAL_LAST ? TCP_EPHEMERAL_FIRST : p + 1;

        if (!port_used(p))
            return p;
    }

    return 0;
}

/* ---- Sending ---- */

static uint16_t tcp_checksum(uint32_t src, uint32_t dst, const uint8_t *seg, uint32_t len)
{
    uint8_t pseudo[12];

    put_be32(pseudo, src);
    put_be32(pseudo + 4, dst);
    pseudo[8] = 0;
    pseudo[9] = IPPROTO_TCP;
    put_be16(pseudo + 10, (uint16_t)len);

    return inet_csum_fold(inet_csum_add(inet_csum_add(0, pseudo, sizeof(pseudo)), seg, len));
}

/*
 * Prepends the TCP header and sends. Options: MSS if mss != 0, window
 * scale if wscale >= 0 (both only on SYNs). Consumes nb.
 */
static int transmit(netbuf_t *nb, uint32_t src, uint16_t sport, uint32_t dst, uint16_t dport,
                    uint32_t seq, uint32_t ack, uint8_t flags, uint16_t window, uint16_t mss,
                    int wscale, uint8_t ttl)
{
    uint32_t hlen = TCP_HLEN + (mss ? 4 : 0) + (wscale >= 0 ? 4 : 0);
    uint8_t *h = netbuf_push(nb, hlen);

    if (!h)
    {
        netbuf_free(nb);
        return -ENOMEM;
    }

    put_be16(h, sport);
    put_be16(h + 2, dport);
    put_be32(h + 4, seq);
    put_be32(h + 8, (flags & ACK) ? ack : 0);
    h[12] = (uint8_t)((hlen / 4) << 4);
    h[13] = flags;
    put_be16(h + 14, window);
    put_be16(h + 16, 0);
    put_be16(h + 18, 0);                /* urgent pointer */

    uint8_t *o = h + TCP_HLEN;

    if (mss)
    {
        o[0] = OPT_MSS;
        o[1] = 4;
        put_be16(o + 2, mss);
        o += 4;
    }

    if (wscale >= 0)
    {
        o[0] = OPT_NOP;
        o[1] = OPT_WSCALE;
        o[2] = 3;
        o[3] = (uint8_t)wscale;
    }

    put_be16(h + 16, tcp_checksum(src, dst, h, nb->len));
    stats.segments_sent++;

    return ipv4_output(src, dst, IPPROTO_TCP, ttl, nb);
}

/* A reset (or other bare control segment) outside any connection. */
static void send_control(uint32_t src, uint16_t sport, uint32_t dst, uint16_t dport,
                         uint32_t seq, uint32_t ack, uint8_t flags)
{
    netbuf_t *nb = netbuf_alloc();

    if (!nb)
        return;

    if (flags & RST)
        stats.resets_sent++;

    transmit(nb, src, sport, dst, dport, seq, ack, flags, 0, 0, -1, 0);
}

/*
 * The window to advertise, in bytes: free receive space, up to what the
 * 16-bit field holds after scaling. Receiver silly window avoidance
 * (RFC 1122 4.2.3.3): the right edge only moves by at least min(half the
 * buffer, one MSS).
 */
static uint32_t rcv_window(const tcb_t *t)
{
    uint32_t max = 65535u << t->rcv_scale;

    if (!t->rbuf || t->rd_shut)
        return t->rd_shut ? MIN((uint32_t)TCP_RCVBUF, max) : 0;

    uint32_t space = TCP_RCVBUF - t->r_len;
    uint32_t offered = SEQ_GT(t->rcv_adv, t->rcv_nxt) ? t->rcv_adv - t->rcv_nxt : 0;
    uint32_t step = MIN((uint32_t)TCP_RCVBUF / 2, (uint32_t)t->mss);

    if (space > max)
        space = max;

    if (space > offered && space - offered < step)
        return offered;

    return space;
}

/* Sends one segment of the connection: seq, flags, and len bytes of sbuf from offset off. */
static int send_segment(tcb_t *t, uint32_t seq, uint8_t flags, uint32_t off, uint32_t len)
{
    netbuf_t *nb = netbuf_alloc();

    if (!nb)
        return -ENOMEM;

    if (len)
    {
        uint8_t *p = netbuf_put(nb, len);
        uint32_t at = (t->s_start + off) % TCP_SNDBUF;
        uint32_t first = MIN(len, TCP_SNDBUF - at);

        memcpy(p, t->sbuf + at, first);
        memcpy(p + first, t->sbuf, len - first);
    }

    /* The window in a SYN is never scaled (RFC 7323 2.2); later ones are, rounded down. */
    uint32_t window = rcv_window(t);
    uint32_t field = (flags & SYN) ? MIN(window, 65535u) : window >> t->rcv_scale;
    uint32_t advertised = (flags & SYN) ? field : field << t->rcv_scale;

    /* A bare SYN acknowledges nothing: rcv_nxt means nothing yet. */
    if (flags & ACK)
    {
        if (SEQ_GT(t->rcv_nxt + advertised, t->rcv_adv))
            t->rcv_adv = t->rcv_nxt + advertised;

        t->ack_now = 0;
    }

    uint16_t mss = 0;
    int wscale = -1;

    /* Our SYN offers window scaling; our SYN+ACK only agrees if the peer offered it. */
    if (flags & SYN)
    {
        mss = our_mss(t->remote_addr);

        if (t->state == TCP_SYN_SENT || t->ws_ok)
            wscale = TCP_WSCALE;
    }

    uint8_t ttl = t->so ? t->so->ttl : 0;

    if (flags & RST)
        stats.resets_sent++;

    return transmit(nb, t->local_addr, t->local_port, t->remote_addr, t->remote_port,
                    seq, t->rcv_nxt, flags, (uint16_t)field, mss, wscale, ttl);
}

static void arm_rtx(tcb_t *t)
{
    t->rtx_at = deadline_in(t->rto_ms);
}

/*
 * Sends what the state, the buffer and the peer's window allow, then an
 * ACK if one is owed and nothing carried it. Returns the first send error
 * (connect uses it to fail at once without a route).
 */
static int output(tcb_t *t)
{
    int err = 0;

    if (t->state == TCP_SYN_SENT || t->state == TCP_SYN_RCVD)
    {
        if (t->snd_nxt == t->iss)
        {
            uint8_t flags = t->state == TCP_SYN_SENT ? SYN : SYN | ACK;

            err = send_segment(t, t->iss, flags, 0, 0);
            t->snd_nxt = t->iss + 1;

            if (SEQ_GT(t->snd_nxt, t->snd_max))
                t->snd_max = t->snd_nxt;

            if (!t->rtt_timing && t->rtx_count == 0)
            {
                t->rtt_timing = 1;
                t->rtt_seq = t->iss;
                t->rtt_start = now();
            }

            if (!t->rtx_at)
                arm_rtx(t);
        }
        else if (t->ack_now && t->state == TCP_SYN_RCVD)
        {
            /* The peer sent its SYN again: our SYN+ACK may have been lost. */
            err = send_segment(t, t->iss, SYN | ACK, 0, 0);
        }

        return err;
    }

    if (t->state == TCP_CLOSED || t->state == TCP_LISTEN)
        return 0;

    int sent = 0;

    while (can_send_data(t->state))
    {
        uint32_t off = SEQ_GT(t->snd_nxt, t->sbuf_seq) ? t->snd_nxt - t->sbuf_seq : 0;

        if (off > t->s_len)
            off = t->s_len;

        uint32_t avail = t->s_len - off;
        uint32_t inflight = t->snd_nxt - t->snd_una;
        uint32_t usable = t->snd_wnd > inflight ? t->snd_wnd - inflight : 0;
        uint32_t n = MIN(MIN(avail, (uint32_t)t->mss), usable);
        int fin = t->fin_queued && off + n == t->s_len && t->snd_nxt + n == t->fin_seq;

        if (n == 0 && !fin)
            break;

        uint8_t flags = ACK | (n ? PSH : 0) | (fin ? FIN : 0);
        int r = send_segment(t, t->snd_nxt, flags, off, n);

        if (r && !err)
            err = r;

        /* Time one new segment at a time; never a retransmission (Karn). */
        if (!t->rtt_timing && n && t->snd_nxt == t->snd_max)
        {
            t->rtt_timing = 1;
            t->rtt_seq = t->snd_nxt;
            t->rtt_start = now();
        }

        t->snd_nxt += n + (fin ? 1 : 0);

        if (SEQ_GT(t->snd_nxt, t->snd_max))
            t->snd_max = t->snd_nxt;

        if (!t->rtx_at)
            arm_rtx(t);

        sent = 1;

        if (fin)
            break;
    }

    /* Data waits for a zero window to open: the timer sends probes. */
    if (can_send_data(t->state) && t->snd_wnd == 0 && t->snd_una == t->snd_max &&
        t->s_len > 0 && !t->rtx_at)
        arm_rtx(t);

    if (!sent && t->ack_now)
    {
        int r = send_segment(t, t->snd_nxt, ACK, 0, 0);

        if (r && !err)
            err = r;
    }

    return err;
}

/* ---- Ending connections ---- */

static void wake_all(tcb_t *t)
{
    wait_queue_wake_all(&t->rwait);
    wait_queue_wake_all(&t->wwait);
    wait_queue_wake_all(&t->accept_wait);
    poll_wake();
}

/* Takes a child out of its listener's books (it was refused, reset, or accepted). */
static void detach_child(tcb_t *t)
{
    tcb_t *l = t->listener;

    if (!l)
        return;

    if (t->queued)
    {
        for (tcb_t **link = &l->accept_head; *link; link = &(*link)->accept_next)
        {
            if (*link == t)
            {
                *link = t->accept_next;
                break;
            }
        }

        l->accept_tail = 0;

        for (tcb_t *c = l->accept_head; c; c = c->accept_next)
            l->accept_tail = c;

        t->queued = 0;
    }

    l->children--;
    t->listener = 0;
}

/*
 * The connection is over (err = -errno to report, or 0). A tcb without a
 * socket is freed; with one it stays CLOSED until the socket is closed.
 * Returns 1 if t was freed.
 */
static int finish(tcb_t *t, int err)
{
    t->state = TCP_CLOSED;
    t->rtx_at = t->end_at = 0;

    if (t->listener)
        detach_child(t);

    if (!t->so)
    {
        tcb_free(t);
        return 1;
    }

    if (err)
        t->so->error = err;

    t->so->connected = 0;
    wake_all(t);
    return 0;
}

static void reset_connection(tcb_t *t)
{
    send_segment(t, t->snd_max, RST | ACK, 0, 0);
}

static void enter_time_wait(tcb_t *t)
{
    t->state = TCP_TIME_WAIT;
    t->rtx_at = 0;
    t->end_at = deadline_in(TCP_TIME_WAIT_MS);
    wake_all(t);
}

/* Queues our FIN after the buffered data (close or shutdown). */
static void queue_fin(tcb_t *t)
{
    if (t->fin_queued)
        return;

    t->fin_queued = 1;
    t->fin_seq = t->sbuf_seq + t->s_len;

    if (t->state == TCP_ESTABLISHED || t->state == TCP_SYN_RCVD)
        t->state = TCP_FIN_WAIT1;
    else if (t->state == TCP_CLOSE_WAIT)
        t->state = TCP_LAST_ACK;
}

/* ---- Timers ---- */

static void update_rtt(tcb_t *t, uint32_t sample_ms)
{
    /* RFC 6298 2.2 / 2.3 with G = one netd tick */
    if (!t->have_rtt)
    {
        t->srtt_ms = sample_ms;
        t->rttvar_ms = sample_ms / 2;
        t->have_rtt = 1;
    }
    else
    {
        uint32_t diff = t->srtt_ms > sample_ms ? t->srtt_ms - sample_ms : sample_ms - t->srtt_ms;

        t->rttvar_ms = (3 * t->rttvar_ms + diff) / 4;
        t->srtt_ms = (7 * t->srtt_ms + sample_ms) / 8;
    }

    uint32_t g = ticks_to_ms(NET_TIMER_TICKS);
    uint32_t rto = t->srtt_ms + (4 * t->rttvar_ms > g ? 4 * t->rttvar_ms : g);

    if (rto < TCP_RTO_MIN_MS)
        rto = TCP_RTO_MIN_MS;

    if (rto > TCP_RTO_MAX_MS)
        rto = TCP_RTO_MAX_MS;

    t->rto_ms = rto;
}

static void back_off(tcb_t *t)
{
    t->rto_ms = t->rto_ms * 2 > TCP_RTO_MAX_MS ? TCP_RTO_MAX_MS : t->rto_ms * 2;
    t->rtt_timing = 0;
}

/* The retransmission timer went off. Returns 1 if t was freed. */
static int retransmit_timeout(tcb_t *t)
{
    t->rtx_at = 0;

    if (t->state == TCP_SYN_SENT || t->state == TCP_SYN_RCVD)
    {
        if (++t->rtx_count > TCP_SYN_RETRIES)
        {
            stats.timeouts++;
            return finish(t, -ETIMEDOUT);
        }

        back_off(t);
        stats.retransmits++;
        t->snd_nxt = t->iss;
        output(t);
        return 0;
    }

    if (t->snd_una != t->snd_max)
    {
        if (++t->rtx_count > TCP_RETRIES)
        {
            stats.timeouts++;
            reset_connection(t);
            return finish(t, -ETIMEDOUT);
        }

        /* Go back to the oldest unacknowledged byte and send from there again. */
        back_off(t);
        stats.retransmits++;
        t->recovering = 1;
        t->recover = t->snd_max;
        t->dupacks = 0;
        t->snd_nxt = t->snd_una;
        output(t);
        return 0;
    }

    /* Zero window probe: one byte past the window, so the peer answers with its window. */
    if (can_send_data(t->state) && t->snd_wnd == 0 && t->s_len > 0)
    {
        uint32_t off = t->snd_nxt - t->sbuf_seq;

        if (off < t->s_len)
        {
            back_off(t);
            send_segment(t, t->snd_nxt, ACK, off, 1);
            t->snd_nxt++;
            t->snd_max = t->snd_nxt;
            arm_rtx(t);
        }
    }

    return 0;
}

void tcp_timer(void)
{
    kmutex_lock(&tcp_lock);

    tcb_t *next;

    for (tcb_t *t = tcbs; t; t = next)
    {
        next = t->next;

        if (expired(t->end_at))
        {
            /* TIME_WAIT over, or an orphan gave up waiting in FIN_WAIT2. */
            if (finish(t, 0))
                continue;
        }

        if (expired(t->rtx_at))
            retransmit_timeout(t);
    }

    kmutex_unlock(&tcp_lock);
}

/* ---- Receiving ---- */

typedef struct
{
    uint32_t src, dst;
    uint16_t sport, dport;
    uint32_t seq, ack;
    uint8_t flags;
    uint16_t window;                /* as sent: shift it by snd_scale unless SYN */
    uint16_t mss;                   /* option, 0 if absent */
    int wscale;                     /* option, -1 if absent */
    const uint8_t *data;
    uint32_t len;                   /* payload bytes */
} segment_t;

static uint32_t seg_len(const segment_t *s)
{
    return s->len + ((s->flags & SYN) ? 1 : 0) + ((s->flags & FIN) ? 1 : 0);
}

/* RFC 793 "reset generation" for a segment no connection takes. */
static void refuse(const segment_t *s)
{
    if (s->flags & RST)
        return;

    if (s->flags & ACK)
        send_control(s->dst, s->dport, s->src, s->sport, s->ack, 0, RST);
    else
        send_control(s->dst, s->dport, s->src, s->sport, 0, s->seq + seg_len(s), RST | ACK);
}

/* Copies n bytes into the receive ring, pos bytes after r_start. */
static void copy_to(tcb_t *t, uint32_t pos, const uint8_t *data, uint32_t n)
{
    uint32_t at = (t->r_start + pos) % TCP_RCVBUF;
    uint32_t first = MIN(n, TCP_RCVBUF - at);

    memcpy(t->rbuf + at, data, first);
    memcpy(t->rbuf, data + first, n - first);
}

/* Window scale option of a SYN: both sides offered it, or neither uses it (RFC 7323 2.2). */
static void negotiate_wscale(tcb_t *t, const segment_t *s)
{
    if (s->wscale >= 0)
    {
        t->ws_ok = 1;
        t->snd_scale = (uint8_t)(s->wscale > WSCALE_MAX ? WSCALE_MAX : s->wscale);
        t->rcv_scale = TCP_WSCALE;
    }
    else
    {
        t->ws_ok = 0;
        t->snd_scale = t->rcv_scale = 0;
    }
}

/* A SYN for a listener: a child in SYN_RCVD answers it. */
static void passive_open(tcb_t *l, const segment_t *s)
{
    if (l->children >= l->backlog)
    {
        stats.backlog_drops++;
        return;                         /* the peer retries its SYN */
    }

    tcb_t *t = tcb_alloc();

    if (!t || alloc_buffers(t) != 0)
    {
        if (t)
            tcb_free(t);
        return;
    }

    init_connection(t);
    t->local_addr = s->dst;
    t->local_port = s->dport;
    t->remote_addr = s->src;
    t->remote_port = s->sport;
    t->irs = s->seq;
    t->rcv_nxt = s->seq + 1;
    t->rcv_adv = t->rcv_nxt;
    t->snd_wnd = s->window;
    t->snd_wl1 = s->seq;
    t->snd_wl2 = t->iss;
    t->mss = MIN(s->mss ? s->mss : TCP_MSS_DEFAULT, our_mss(s->src));
    negotiate_wscale(t, s);
    t->state = TCP_SYN_RCVD;
    t->listener = l;
    l->children++;

    stats.passive_opens++;
    output(t);
}

/* SYN_SENT (RFC 793 3.9, "If the state is SYN-SENT"). */
static void input_syn_sent(tcb_t *t, const segment_t *s)
{
    int ack_ok = 0;

    if (s->flags & ACK)
    {
        if (SEQ_LEQ(s->ack, t->iss) || SEQ_GT(s->ack, t->snd_max))
        {
            refuse(s);
            return;
        }

        ack_ok = 1;
    }

    if (s->flags & RST)
    {
        if (ack_ok)
        {
            stats.resets_received++;
            finish(t, -ECONNREFUSED);
        }
        return;
    }

    if (!(s->flags & SYN))
        return;

    t->irs = s->seq;
    t->rcv_nxt = s->seq + 1;
    t->rcv_adv = t->rcv_nxt;
    t->snd_wnd = s->window;
    t->snd_wl1 = s->seq;
    t->snd_wl2 = s->ack;
    t->mss = MIN(s->mss ? s->mss : TCP_MSS_DEFAULT, our_mss(t->remote_addr));

    if (ack_ok)
    {
        negotiate_wscale(t, s);
        if (t->rtt_timing && t->rtx_count == 0)
            update_rtt(t, ticks_to_ms(now() - t->rtt_start));

        t->rtt_timing = 0;
        t->snd_una = s->ack;
        t->rtx_at = 0;
        t->rtx_count = 0;
        t->state = TCP_ESTABLISHED;
        t->opened = 1;
        stats.established++;
        t->ack_now = 1;

        if (t->so)
            t->so->connected = 1;       /* a non-blocking connect learns it from poll */

        output(t);
        wake_all(t);
        return;
    }

    /* Simultaneous open: answer with SYN+ACK (agreeing to scaling only if the peer offered it). */
    t->ws_ok = s->wscale >= 0;
    t->snd_scale = t->ws_ok ? (uint8_t)(s->wscale > WSCALE_MAX ? WSCALE_MAX : s->wscale) : 0;
    t->rcv_scale = t->ws_ok ? TCP_WSCALE : 0;
    t->state = TCP_SYN_RCVD;
    t->snd_nxt = t->iss;
    t->rtx_at = 0;
    output(t);
}

/* Is the segment inside our receive window (RFC 793 acceptability test)? */
static int acceptable(const tcb_t *t, const segment_t *s)
{
    uint32_t wnd = t->rbuf ? TCP_RCVBUF - t->r_len : 0;
    uint32_t len = seg_len(s);

    if (t->rd_shut || (wnd == 0 && (t->state == TCP_FIN_WAIT2 || t->state == TCP_TIME_WAIT)))
        wnd = TCP_RCVBUF;

    if (len == 0)
        return wnd == 0 ? s->seq == t->rcv_nxt
                        : SEQ_GEQ(s->seq, t->rcv_nxt) && SEQ_LT(s->seq, t->rcv_nxt + wnd);

    if (wnd == 0)
        return 0;

    return (SEQ_GEQ(s->seq, t->rcv_nxt) && SEQ_LT(s->seq, t->rcv_nxt + wnd)) ||
           (SEQ_GEQ(s->seq + len - 1, t->rcv_nxt) && SEQ_LT(s->seq + len - 1, t->rcv_nxt + wnd));
}

/* An ACK that moves snd_una: frees sent data, times the round trip, restarts the timer. */
static void new_ack(tcb_t *t, uint32_t ack)
{
    if (SEQ_GT(ack, t->sbuf_seq))
    {
        uint32_t n = MIN(ack - t->sbuf_seq, t->s_len);

        t->s_start = (t->s_start + n) % TCP_SNDBUF;
        t->s_len -= n;
        t->sbuf_seq += n;
    }

    if (t->rtt_timing && SEQ_GT(ack, t->rtt_seq))
    {
        update_rtt(t, ticks_to_ms(now() - t->rtt_start));
        t->rtt_timing = 0;
    }

    t->snd_una = ack;
    t->rtx_count = 0;
    t->dupacks = 0;

    if (SEQ_LT(t->snd_nxt, ack))
        t->snd_nxt = ack;

    if (t->recovering)
    {
        if (SEQ_GEQ(ack, t->recover))
            t->recovering = 0;
        else
            t->snd_nxt = ack;           /* partial ACK: the next hole, resend from it */
    }

    t->rtx_at = 0;

    if (t->snd_una != t->snd_max)
        arm_rtx(t);

    wake(&t->wwait);
}

/* A FIN in sequence (directly, or once the data before an early one came). */
static void receive_fin(tcb_t *t)
{
    t->fin_received = 1;
    t->rcv_nxt++;
    t->ooo_fin = 0;
    wake(&t->rwait);

    switch (t->state)
    {
        case TCP_ESTABLISHED:
            t->state = TCP_CLOSE_WAIT;
            break;

        case TCP_FIN_WAIT1:
            if (fin_acked(t))
                enter_time_wait(t);
            else
                t->state = TCP_CLOSING;
            break;

        case TCP_FIN_WAIT2:
            enter_time_wait(t);
            break;
    }
}

/*
 * Data that starts past rcv_nxt: copied to its place in the receive ring
 * (if it fits in the window) and its range remembered, so it need not be
 * sent again once the hole before it is filled.
 */
static void keep_out_of_order(tcb_t *t, uint32_t seq, const uint8_t *data, uint32_t len, int fin)
{
    uint32_t off = seq - t->rcv_nxt;
    uint32_t space = TCP_RCVBUF - t->r_len;

    stats.out_of_order++;

    if (off >= space)
    {
        stats.ooo_dropped++;
        return;
    }

    if (len > space - off)
    {
        len = space - off;
        fin = 0;
    }

    if (len)
    {
        /* Merge with every range it touches; the result replaces them. */
        uint32_t start = seq, end = seq + len;
        int n = 0;

        for (int i = 0; i < t->ooo_count; i++)
        {
            if (SEQ_LT(end, t->ooo[i].start) || SEQ_GT(start, t->ooo[i].end))
            {
                t->ooo[n++] = t->ooo[i];
                continue;
            }

            if (SEQ_LT(t->ooo[i].start, start))
                start = t->ooo[i].start;

            if (SEQ_GT(t->ooo[i].end, end))
                end = t->ooo[i].end;
        }

        if (n >= TCP_OOO_MAX)
        {
            stats.ooo_dropped++;        /* too many separate holes: let it be sent again */
            return;
        }

        copy_to(t, t->r_len + off, data, len);
        t->ooo[n].start = start;
        t->ooo[n].end = end;
        t->ooo_count = n + 1;
    }

    if (fin)
    {
        t->ooo_fin = 1;
        t->ooo_fin_seq = seq + len;
    }
}

/* rcv_nxt moved: ranges kept from before that now follow on become readable. */
static void absorb_out_of_order(tcb_t *t)
{
    int moved = 1;

    while (moved)
    {
        moved = 0;

        for (int i = 0; i < t->ooo_count; i++)
        {
            if (SEQ_GT(t->ooo[i].start, t->rcv_nxt))
                continue;

            if (SEQ_GT(t->ooo[i].end, t->rcv_nxt))
            {
                t->r_len += t->ooo[i].end - t->rcv_nxt;
                t->rcv_nxt = t->ooo[i].end;
            }

            t->ooo[i] = t->ooo[--t->ooo_count];
            moved = 1;
            break;
        }
    }

    if (t->ooo_fin && !t->fin_received && t->rcv_nxt == t->ooo_fin_seq)
        receive_fin(t);
}

/* Synchronized states and SYN_RCVD (RFC 793 3.9, "Otherwise"). Returns 1 if t was freed. */
static int input_synchronized(tcb_t *t, const segment_t *s)
{
    /* 1. Sequence number */
    if (!acceptable(t, s))
    {
        if (!(s->flags & RST))
        {
            t->ack_now = 1;
            output(t);
        }
        return 0;
    }

    /* 2. Reset: only exactly at rcv_nxt; elsewhere in the window gets a challenge ACK (RFC 5961). */
    if (s->flags & RST)
    {
        if (s->seq != t->rcv_nxt)
        {
            t->ack_now = 1;
            output(t);
            return 0;
        }

        stats.resets_received++;

        int quiet = t->state == TCP_SYN_RCVD || t->state == TCP_CLOSING ||
                    t->state == TCP_LAST_ACK || t->state == TCP_TIME_WAIT;

        return finish(t, quiet ? 0 : -ECONNRESET);
    }

    /* 3. A SYN in a synchronized connection: challenge ACK. */
    if (s->flags & SYN)
    {
        t->ack_now = 1;
        output(t);
        return 0;
    }

    if (!(s->flags & ACK))
        return 0;

    /* 4. Acknowledgment */
    if (t->state == TCP_SYN_RCVD)
    {
        if (SEQ_LEQ(s->ack, t->snd_una) || SEQ_GT(s->ack, t->snd_max))
        {
            refuse(s);
            return 0;
        }

        t->state = TCP_ESTABLISHED;
        t->opened = 1;
        stats.established++;
        t->snd_wnd = (uint32_t)s->window << t->snd_scale;
        t->snd_wl1 = s->seq;
        t->snd_wl2 = s->ack;

        if (t->so)
            t->so->connected = 1;       /* simultaneous open */

        if (t->listener)
        {
            tcb_t *l = t->listener;

            t->queued = 1;
            t->accept_next = 0;

            if (l->accept_tail)
                l->accept_tail->accept_next = t;
            else
                l->accept_head = t;

            l->accept_tail = t;
            wake(&l->accept_wait);
        }

        wake_all(t);
    }

    if (SEQ_GT(s->ack, t->snd_max))
    {
        t->ack_now = 1;                 /* acknowledges something never sent */
        output(t);
        return 0;
    }

    uint32_t wnd = (uint32_t)s->window << t->snd_scale;
    int window_changed = wnd != t->snd_wnd;

    if (SEQ_GT(s->ack, t->snd_una))
    {
        new_ack(t, s->ack);
    }
    else if (s->ack == t->snd_una && s->len == 0 && !(s->flags & FIN) && !window_changed &&
             t->snd_una != t->snd_max)
    {
        /* Three duplicate ACKs: that segment was lost. Send it again now (RFC 5681 3.2). */
        if (++t->dupacks == 3 && !t->recovering)
        {
            uint32_t off = t->snd_una - t->sbuf_seq;
            uint32_t n = MIN(t->s_len - MIN(off, t->s_len), (uint32_t)t->mss);

            stats.fast_retransmits++;
            t->recovering = 1;
            t->recover = t->snd_max;
            t->rtt_timing = 0;

            if (n)
                send_segment(t, t->snd_una, ACK | PSH, off, n);
        }
    }

    /* The peer is alive and still says "window 0": keep probing as long as it takes. */
    if (wnd == 0 && s->ack == t->snd_una)
        t->rtx_count = 0;

    if (SEQ_LT(t->snd_wl1, s->seq) || (t->snd_wl1 == s->seq && SEQ_LEQ(t->snd_wl2, s->ack)))
    {
        t->snd_wnd = wnd;
        t->snd_wl1 = s->seq;
        t->snd_wl2 = s->ack;

        if (window_changed)
            wake(&t->wwait);
    }

    switch (t->state)
    {
        case TCP_FIN_WAIT1:
            if (fin_acked(t))
            {
                t->state = TCP_FIN_WAIT2;
                t->rtx_at = 0;

                if (!t->so)
                    t->end_at = deadline_in(TCP_FIN_WAIT2_MS);
            }
            break;

        case TCP_CLOSING:
            if (fin_acked(t))
                enter_time_wait(t);
            break;

        case TCP_LAST_ACK:
            if (fin_acked(t))
                return finish(t, 0);
            break;
    }

    /* 5. Data */
    if (s->len && (t->state == TCP_ESTABLISHED || t->state == TCP_FIN_WAIT1 ||
                   t->state == TCP_FIN_WAIT2))
    {
        /* Nobody will read it: the socket is gone (RFC 2525 2.17). */
        if (!t->so && !t->listener)
        {
            reset_connection(t);
            return finish(t, 0);
        }

        if (SEQ_GT(s->seq, t->rcv_nxt))
        {
            /* Kept for later; the duplicate ACK tells the sender where the hole is. */
            if (!t->rd_shut)
                keep_out_of_order(t, s->seq, s->data, s->len, (s->flags & FIN) != 0);

            t->ack_now = 1;
            output(t);
            return 0;
        }

        uint32_t skip = t->rcv_nxt - s->seq;    /* already have these */

        if (skip < s->len)
        {
            uint32_t n = s->len - skip;

            if (t->rd_shut)
            {
                t->rcv_nxt += n;        /* read side shut: accept and forget */
            }
            else
            {
                n = MIN(n, TCP_RCVBUF - t->r_len);
                copy_to(t, t->r_len, s->data + skip, n);
                t->r_len += n;
                t->rcv_nxt += n;
                absorb_out_of_order(t);
                wake(&t->rwait);
            }
        }

        t->ack_now = 1;
    }

    /* 6. FIN, once everything before it is in */
    if ((s->flags & FIN) && t->state != TCP_CLOSED)
    {
        if (!t->fin_received && s->seq + s->len == t->rcv_nxt)
        {
            receive_fin(t);
        }
        else if (t->state == TCP_TIME_WAIT)
        {
            t->end_at = deadline_in(TCP_TIME_WAIT_MS);  /* our last ACK was lost */
        }

        t->ack_now = 1;
    }

    output(t);
    return 0;
}

static void tcp_input(netdev_t *dev, netbuf_t *nb, const ipv4_meta_t *ip)
{
    (void)dev;

    const uint8_t *h = nb->data;
    uint32_t len = nb->len;

    kmutex_lock(&tcp_lock);
    stats.segments_received++;

    uint32_t hlen = len >= TCP_HLEN ? (h[12] >> 4) * 4u : 0;

    if (hlen < TCP_HLEN || hlen > len || tcp_checksum(ip->src, ip->dst, h, len) != 0)
    {
        stats.bad++;
        goto out;
    }

    /* No TCP over broadcast. */
    if (ip->broadcast)
        goto out;

    if (drop_every && ++drop_counter % drop_every == 0)
    {
        stats.debug_drops++;
        goto out;
    }

    segment_t s;

    s.src = ip->src;
    s.dst = ip->dst;
    s.sport = get_be16(h);
    s.dport = get_be16(h + 2);
    s.seq = get_be32(h + 4);
    s.ack = get_be32(h + 8);
    s.flags = h[13];
    s.window = get_be16(h + 14);
    s.mss = 0;
    s.wscale = -1;
    s.data = h + hlen;
    s.len = len - hlen;

    for (uint32_t i = TCP_HLEN; i < hlen;)
    {
        uint8_t kind = h[i];

        if (kind == OPT_END)
            break;

        if (kind == OPT_NOP)
        {
            i++;
            continue;
        }

        if (i + 1 >= hlen || h[i + 1] < 2 || i + h[i + 1] > hlen)
            break;

        if (kind == OPT_MSS && h[i + 1] == 4)
            s.mss = get_be16(h + i + 2);

        if (kind == OPT_WSCALE && h[i + 1] == 3 && (s.flags & SYN))
            s.wscale = h[i + 2];

        i += h[i + 1];
    }

    if (s.mss && s.mss < 64)
        s.mss = 64;

    tcb_t *t = lookup(s.dst, s.dport, s.src, s.sport);

    if (!t)
    {
        refuse(&s);
        goto out;
    }

    if (t->state == TCP_LISTEN)
    {
        if (s.flags & RST)
            goto out;

        if (s.flags & ACK)
            refuse(&s);
        else if (s.flags & SYN)
            passive_open(t, &s);

        goto out;
    }

    if (t->state == TCP_SYN_SENT)
        input_syn_sent(t, &s);
    else
        input_synchronized(t, &s);

out:
    kmutex_unlock(&tcp_lock);
    netbuf_free(nb);
}

void tcp_icmp_error(const uint8_t *inner, const uint8_t *tcp, uint8_t type, uint8_t code)
{
    uint32_t local = get_be32(inner + 12);
    uint32_t remote = get_be32(inner + 16);
    uint16_t sport = get_be16(tcp);
    uint16_t dport = get_be16(tcp + 2);

    kmutex_lock(&tcp_lock);

    tcb_t *t = lookup(local, sport, remote, dport);

    /* Only a connect in progress gives up: for others it may be a passing problem (RFC 1122). */
    if (t && t->state == TCP_SYN_SENT && t->remote_port == dport)
    {
        int err = type != ICMP_DEST_UNREACH ? -EHOSTUNREACH
                : code == ICMP_PORT_UNREACH || code == ICMP_PROTO_UNREACH ? -ECONNREFUSED
                : code == ICMP_NET_UNREACH ? -ENETUNREACH : -EHOSTUNREACH;

        finish(t, err);
    }

    kmutex_unlock(&tcp_lock);
}

/* ---- Socket calls ---- */

/* Sleeps on wq with tcp_lock let go. Returns 0, WAIT_TIMEOUT, or -1 if killed. */
static int sleep_on(wait_queue_t *wq, uint32_t ticks)
{
    uint32_t flags = irq_save();

    /* Interrupts stay off until we sleep, so a wake-up after the unlock is not lost. */
    kmutex_unlock(&tcp_lock);

    int r = ticks ? wait_queue_sleep_timeout(wq, 1, ticks) : wait_queue_sleep(wq, 1);

    irq_restore(flags);
    kmutex_lock(&tcp_lock);
    return r;
}

/* Waits ahead of a deadline (0 = none). -EAGAIN when it passes, -EINTR if killed, else 0. */
static int wait_until(wait_queue_t *wq, uint32_t deadline)
{
    uint32_t ticks = 0;

    if (deadline)
    {
        int32_t left = (int32_t)(deadline - now());

        if (left <= 0)
            return -EAGAIN;

        ticks = (uint32_t)left;
    }

    int r = sleep_on(wq, ticks);

    if (r < 0)
        return -EINTR;

    return deadline && expired(deadline) ? -EAGAIN : 0;
}

static int take_error(socket_t *so)
{
    int err = so->error;

    so->error = 0;
    return err;
}

static void tcp_attach(socket_t *so)
{
    kmutex_lock(&tcp_lock);

    tcb_t *t = tcb_alloc();

    if (t)
    {
        t->so = so;
        so->pcb = t;
    }

    kmutex_unlock(&tcp_lock);
}

/* May port be bound on addr? Live sockets and listeners hold it; orphans finishing a close do not. */
static int port_free(const tcb_t *self, uint32_t addr, uint16_t port)
{
    for (tcb_t *t = tcbs; t; t = t->next)
    {
        if (t == self || t->local_port != port || (!t->so && t->state != TCP_LISTEN))
            continue;

        if (!t->local_addr || !addr || t->local_addr == addr)
            return 0;
    }

    return 1;
}

static int tcp_bind(socket_t *so, uint32_t addr, uint16_t port)
{
    kmutex_lock(&tcp_lock);

    tcb_t *t = so->pcb;
    int err = 0;

    if (t->local_port || t->state != TCP_CLOSED)
        err = -EINVAL;
    else if (port == 0 && !(port = pick_ephemeral()))
        err = -EADDRINUSE;
    else if (!port_free(t, addr, port))
        err = -EADDRINUSE;

    if (!err)
    {
        t->local_addr = addr;
        t->local_port = port;
        so->local_addr = addr;
        so->local_port = port;
    }

    kmutex_unlock(&tcp_lock);
    return err;
}

static int tcp_connect(socket_t *so, uint32_t addr, uint16_t port, int nonblock)
{
    if (!addr || !port)
        return -EINVAL;

    if (ipv4_is_broadcast(addr))
        return -ENETUNREACH;

    kmutex_lock(&tcp_lock);

    tcb_t *t = so->pcb;
    int err = 0;

    switch (t->state)
    {
        case TCP_CLOSED:
            /* A non-blocking attempt that failed: connect again reports why (once). */
            if (so->error && !t->opened)
                err = take_error(so);
            break;

        case TCP_SYN_SENT:
        case TCP_SYN_RCVD:
            err = -EALREADY;
            break;

        case TCP_LISTEN:
            err = -EINVAL;
            break;

        default:
            err = -EISCONN;
            break;
    }

    uint32_t src = t->local_addr ? t->local_addr : ipv4_source_for(addr);

    if (!err && !src)
        err = -ENETUNREACH;

    if (!err && !t->local_port && !(t->local_port = pick_ephemeral()))
        err = -EADDRNOTAVAIL;

    /* The same four numbers as a connection still in TIME_WAIT (or alive). */
    for (tcb_t *o = tcbs; o && !err; o = o->next)
    {
        if (o != t && o->state != TCP_CLOSED && o->state != TCP_LISTEN &&
            o->local_port == t->local_port && o->local_addr == src &&
            o->remote_addr == addr && o->remote_port == port)
            err = -EADDRINUSE;
    }

    if (!err)
        err = alloc_buffers(t);

    if (err)
    {
        kmutex_unlock(&tcp_lock);
        return err;
    }

    init_connection(t);
    t->local_addr = src;
    t->remote_addr = addr;
    t->remote_port = port;
    t->mss = MIN((uint16_t)TCP_MSS_DEFAULT, our_mss(addr));
    t->state = TCP_SYN_SENT;
    so->local_addr = src;
    so->local_port = t->local_port;
    so->remote_addr = addr;
    so->remote_port = port;
    so->error = 0;
    stats.active_opens++;

    err = output(t);

    /* No route or interface down: no point in retrying. */
    if (err == -ENETUNREACH || err == -ENETDOWN)
    {
        t->state = TCP_CLOSED;
        t->rtx_at = 0;
        kmutex_unlock(&tcp_lock);
        return err;
    }

    err = 0;

    if (nonblock)
    {
        kmutex_unlock(&tcp_lock);
        return -EINPROGRESS;
    }

    while (t->state == TCP_SYN_SENT || t->state == TCP_SYN_RCVD)
    {
        if (sleep_on(&t->wwait, 0) < 0)
        {
            /* Killed: give the attempt up (a later connect starts over). */
            t->state = TCP_CLOSED;
            t->rtx_at = 0;
            err = -EINTR;
            break;
        }
    }

    if (!err)
    {
        if (t->state == TCP_CLOSED)
        {
            err = take_error(so);

            if (!err)
                err = -ECONNREFUSED;
        }
        else
        {
            so->connected = 1;
        }
    }

    kmutex_unlock(&tcp_lock);
    return err;
}

static int tcp_listen(socket_t *so, int backlog)
{
    kmutex_lock(&tcp_lock);

    tcb_t *t = so->pcb;
    int err = 0;

    if (t->state != TCP_CLOSED && t->state != TCP_LISTEN)
        err = -EINVAL;
    else if (!t->local_port && !(t->local_port = pick_ephemeral()))
        err = -EADDRINUSE;

    if (!err)
    {
        so->local_port = t->local_port;
        t->backlog = backlog < 1 ? 1 : backlog > TCP_BACKLOG_MAX ? TCP_BACKLOG_MAX : backlog;
        t->state = TCP_LISTEN;
    }

    kmutex_unlock(&tcp_lock);
    return err;
}

static int tcp_accept(socket_t *so, socket_t **out, int nonblock)
{
    kmutex_lock(&tcp_lock);

    tcb_t *l = so->pcb;
    uint32_t deadline = so->rcv_timeout ? now() + so->rcv_timeout : 0;
    int err = 0;

    if (deadline == 0 && so->rcv_timeout)
        deadline = 1;

    if (nonblock && l->state == TCP_LISTEN && !l->accept_head)
        err = -EAGAIN;

    while (!err && l->state == TCP_LISTEN && !l->accept_head)
        err = wait_until(&l->accept_wait, deadline);

    if (!err && l->state != TCP_LISTEN)
        err = -EINVAL;

    tcb_t *c = err ? 0 : l->accept_head;
    socket_t *nso = c ? sock_alloc(SOCK_STREAM, IPPROTO_TCP, &tcp_proto) : 0;

    if (c && !nso)
        err = -ENOMEM;

    if (nso)
    {
        detach_child(c);

        c->so = nso;
        nso->pcb = c;
        nso->ttl = so->ttl;
        nso->local_addr = c->local_addr;
        nso->local_port = c->local_port;
        nso->remote_addr = c->remote_addr;
        nso->remote_port = c->remote_port;
        nso->connected = 1;
        *out = nso;
    }

    kmutex_unlock(&tcp_lock);
    return err;
}

static int tcp_shutdown(socket_t *so, int how)
{
    kmutex_lock(&tcp_lock);

    tcb_t *t = so->pcb;
    int err = 0;

    if (!so->connected || !synchronized(t->state))
    {
        err = -ENOTCONN;
    }
    else
    {
        if (how != SHUT_WR)
        {
            t->rd_shut = 1;
            t->r_start = t->r_len = 0;  /* what was not read is thrown away */
            t->ooo_count = 0;
            wake(&t->rwait);
        }

        if (how != SHUT_RD && !t->wr_shut)
        {
            t->wr_shut = 1;
            queue_fin(t);
            output(t);
            wake(&t->wwait);
        }
    }

    kmutex_unlock(&tcp_lock);
    return err;
}

static int tcp_stream_send(socket_t *so, const void *buf, uint32_t len, int flags)
{
    kmutex_lock(&tcp_lock);

    tcb_t *t = so->pcb;
    const uint8_t *p = buf;
    uint32_t done = 0;
    int err = 0;

    while (done < len)
    {
        if (so->error)
        {
            err = take_error(so);
            break;
        }

        if (t->wr_shut || t->fin_queued)
        {
            err = -EPIPE;
            break;
        }

        if (t->state != TCP_ESTABLISHED && t->state != TCP_CLOSE_WAIT)
        {
            err = t->opened ? -EPIPE : -ENOTCONN;
            break;
        }

        uint32_t space = TCP_SNDBUF - t->s_len;

        if (space == 0)
        {
            if (flags & MSG_DONTWAIT)
            {
                err = -EAGAIN;
                break;
            }

            if (sleep_on(&t->wwait, 0) < 0)
            {
                err = -EINTR;
                break;
            }

            continue;
        }

        uint32_t n = MIN(space, len - done);
        uint32_t at = (t->s_start + t->s_len) % TCP_SNDBUF;
        uint32_t first = MIN(n, TCP_SNDBUF - at);

        memcpy(t->sbuf + at, p + done, first);
        memcpy(t->sbuf, p + done + first, n - first);
        t->s_len += n;
        done += n;

        output(t);
    }

    kmutex_unlock(&tcp_lock);

    /* What was written counts, even if an error came after it. */
    return done ? (int)done : err;
}

static int tcp_stream_recv(socket_t *so, void *buf, uint32_t len, int flags)
{
    kmutex_lock(&tcp_lock);

    tcb_t *t = so->pcb;
    uint32_t deadline = so->rcv_timeout ? now() + so->rcv_timeout : 0;
    int result;

    if (deadline == 0 && so->rcv_timeout)
        deadline = 1;

    for (;;)
    {
        if (t->r_len > 0 && len > 0)
        {
            uint32_t n = MIN(len, t->r_len);
            uint32_t first = MIN(n, TCP_RCVBUF - t->r_start);

            memcpy(buf, t->rbuf + t->r_start, first);
            memcpy((uint8_t *)buf + first, t->rbuf, n - first);

            if (!(flags & MSG_PEEK))
            {
                t->r_start = (t->r_start + n) % TCP_RCVBUF;
                t->r_len -= n;

                /* The window opened far enough to tell the peer (rcv_window applies the SWS rule). */
                if (synchronized(t->state) && !t->fin_received &&
                    SEQ_GT(t->rcv_nxt + rcv_window(t), t->rcv_adv))
                {
                    t->ack_now = 1;
                    output(t);
                }
            }

            result = (int)n;
            break;
        }

        if (so->error)
        {
            result = take_error(so);
            break;
        }

        if (t->rd_shut || t->fin_received || len == 0 || (t->state == TCP_CLOSED && t->opened))
        {
            result = 0;                 /* end of stream */
            break;
        }

        if (t->state == TCP_CLOSED || t->state == TCP_LISTEN)
        {
            result = -ENOTCONN;
            break;
        }

        if (flags & MSG_DONTWAIT)
        {
            result = -EAGAIN;
            break;
        }

        result = wait_until(&t->rwait, deadline);

        if (result)
            break;
    }

    kmutex_unlock(&tcp_lock);
    return result;
}

static uint32_t tcp_pending(socket_t *so)
{
    tcb_t *t = so->pcb;
    return t ? t->r_len : 0;
}

/*
 * For poll(). A listener is readable when a connection waits to be
 * accepted. A connection is readable with data, at end of stream, or with
 * an error to report; writable when a write would not wait (room in the
 * send buffer, or a write that fails at once). Like Linux, a socket that
 * is not connected (never, or no more) reports POLLHUP, and a failed
 * connect POLLOUT | POLLERR.
 */
static int tcp_poll(socket_t *so)
{
    kmutex_lock(&tcp_lock);

    tcb_t *t = so->pcb;
    int r = 0;

    if (t && t->state == TCP_LISTEN)
    {
        if (t->accept_head)
            r |= POLLIN;
    }
    else if (t)
    {
        int connecting = t->state == TCP_SYN_SENT || t->state == TCP_SYN_RCVD;
        int sending = (t->state == TCP_ESTABLISHED || t->state == TCP_CLOSE_WAIT) &&
                      !t->wr_shut && !t->fin_queued && !so->error;

        if (t->r_len > 0 || t->fin_received || t->rd_shut || (t->state == TCP_CLOSED && t->opened))
            r |= POLLIN;

        if (so->error)
            r |= POLLIN | POLLERR;

        if (!connecting && (!sending || t->s_len < TCP_SNDBUF))
            r |= POLLOUT;

        if (t->state == TCP_CLOSED || (t->fin_received && t->fin_queued))
            r |= POLLHUP;
    }

    kmutex_unlock(&tcp_lock);
    return r;
}

/* The last descriptor is closed: the connection carries on (or ends) on its own. */
static void tcp_close(socket_t *so)
{
    kmutex_lock(&tcp_lock);

    tcb_t *t = so->pcb;

    so->pcb = 0;

    if (!t)
    {
        kmutex_unlock(&tcp_lock);
        return;
    }

    t->so = 0;

    switch (t->state)
    {
        case TCP_LISTEN:
        {
            /* Connections nobody accepted are reset. */
            tcb_t *next;

            for (tcb_t *c = tcbs; c; c = next)
            {
                next = c->next;

                if (c->listener == t)
                {
                    reset_connection(c);
                    finish(c, 0);
                }
            }

            tcb_free(t);
            break;
        }

        case TCP_CLOSED:
        case TCP_SYN_SENT:
            tcb_free(t);
            break;

        case TCP_SYN_RCVD:              /* simultaneous open, half done */
            reset_connection(t);
            tcb_free(t);
            break;

        case TCP_ESTABLISHED:
        case TCP_CLOSE_WAIT:
            /* Data the program never read: tell the peer it was lost (RFC 2525 2.17). */
            if (t->r_len > 0)
            {
                reset_connection(t);
                tcb_free(t);
                break;
            }

            queue_fin(t);
            output(t);
            break;

        case TCP_FIN_WAIT2:
            t->end_at = deadline_in(TCP_FIN_WAIT2_MS);
            break;

        default:
            break;                      /* FIN_WAIT1, CLOSING, LAST_ACK, TIME_WAIT finish alone */
    }

    kmutex_unlock(&tcp_lock);
}

const sock_proto_t tcp_proto =
{
    .attach = tcp_attach,
    .bind = tcp_bind,
    .connect = tcp_connect,
    .send = 0,
    .close = tcp_close,
    .listen = tcp_listen,
    .accept = tcp_accept,
    .shutdown = tcp_shutdown,
    .stream_send = tcp_stream_send,
    .stream_recv = tcp_stream_recv,
    .pending = tcp_pending,
    .poll = tcp_poll,
};

/* ---- Information ---- */

int tcp_get_conn(int index, tcp_conn_info_t *out)
{
    kmutex_lock(&tcp_lock);

    tcb_t *t = tcbs;

    for (int i = 0; t && i < index; i++)
        t = t->next;

    if (t)
    {
        out->state = t->state;
        out->local_addr = t->local_addr;
        out->local_port = t->local_port;
        out->remote_addr = t->remote_addr;
        out->remote_port = t->remote_port;
        out->send_queued = t->s_len;
        out->recv_queued = t->r_len;
        out->rto_ms = t->rto_ms;
        out->orphan = !t->so && !t->listener;
        out->so = t->so;
    }

    kmutex_unlock(&tcp_lock);
    return t != 0;
}

void tcp_get_stats(tcp_stats_t *out)
{
    kmutex_lock(&tcp_lock);
    *out = stats;
    kmutex_unlock(&tcp_lock);
}

void tcp_set_drop(uint32_t every)
{
    kmutex_lock(&tcp_lock);
    drop_every = every;
    drop_counter = 0;
    kmutex_unlock(&tcp_lock);
}

void tcp_init(void)
{
    ipv4_register_protocol(IPPROTO_TCP, tcp_input);
}
