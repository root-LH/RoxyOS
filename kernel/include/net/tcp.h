#ifndef NET_TCP_H
#define NET_TCP_H

#include "../types.h"
#include "../wait.h"

/*
 * TCP (RFC 793, with RFC 1122 / 5681 / 6298 corrections) for SOCK_STREAM
 * sockets. Kept simple: fixed buffers, window scaling (RFC 7323) but no
 * SACK or timestamps, no congestion control, no Nagle. Segments that
 * arrive out of order are kept in the receive buffer (up to
 * TCP_OOO_MAX separate ranges) until the hole before them is filled.
 *
 * One lock covers all of TCP. netd runs input and, every
 * NET_TIMER_TICKS, the timers (retransmission, zero window probes,
 * TIME_WAIT); socket calls run in the calling process.
 */

#define TCP_HLEN            20
#define TCP_SNDBUF          (64 * 1024)
#define TCP_RCVBUF          (128 * 1024)
#define TCP_WSCALE          2           /* our window scale: 65535 << 2 covers TCP_RCVBUF */
#define TCP_OOO_MAX         8           /* out-of-order ranges kept per connection */
#define TCP_MSS_DEFAULT     536         /* when the peer sends no MSS option */
#define TCP_MAX_CONN        64          /* connection blocks, listeners and TIME_WAIT included */
#define TCP_BACKLOG_MAX     16

#define TCP_RTO_INITIAL_MS  1000
#define TCP_RTO_MIN_MS      200
#define TCP_RTO_MAX_MS      60000
#define TCP_SYN_RETRIES     4           /* connect gives up after ~31 s */
#define TCP_RETRIES         8           /* data/FIN retransmissions before the connection is dropped */
#define TCP_TIME_WAIT_MS    30000       /* 2 MSL, with MSL = 15 s */
#define TCP_FIN_WAIT2_MS    60000       /* a closed socket waits this long for the peer's FIN */

#define TCP_EPHEMERAL_FIRST 49152
#define TCP_EPHEMERAL_LAST  65535

/* States (RFC 793 3.2) */
#define TCP_CLOSED       0
#define TCP_LISTEN       1
#define TCP_SYN_SENT     2
#define TCP_SYN_RCVD     3
#define TCP_ESTABLISHED  4
#define TCP_FIN_WAIT1    5
#define TCP_FIN_WAIT2    6
#define TCP_CLOSE_WAIT   7
#define TCP_CLOSING      8
#define TCP_LAST_ACK     9
#define TCP_TIME_WAIT    10

void tcp_init(void);

/* Retransmissions, probes and TIME_WAIT. netd, every NET_TIMER_TICKS. */
void tcp_timer(void);

/* An ICMP error about a segment we sent: a connect in progress fails with it. */
void tcp_icmp_error(const uint8_t *inner, const uint8_t *tcp, uint8_t type, uint8_t code);

const char *tcp_state_name(int state);

/* One connection, for listing (kernel shell "net tcp"). Returns 1 filled, 0 past the end. */
typedef struct
{
    int state;
    uint32_t local_addr, remote_addr;
    uint16_t local_port, remote_port;
    uint32_t send_queued;           /* bytes written, not yet acknowledged */
    uint32_t recv_queued;           /* bytes received, not yet read */
    uint32_t rto_ms;
    int orphan;                     /* its socket is closed */
    const void *so;                 /* its socket (only to compare), 0 = none */
} tcp_conn_info_t;

int tcp_get_conn(int index, tcp_conn_info_t *out);

typedef struct
{
    uint32_t active_opens;          /* connect */
    uint32_t passive_opens;         /* SYN to a listener */
    uint32_t established;
    uint32_t resets_sent;
    uint32_t resets_received;
    uint32_t segments_received;
    uint32_t segments_sent;
    uint32_t retransmits;           /* on timeout */
    uint32_t fast_retransmits;      /* on three duplicate ACKs */
    uint32_t out_of_order;          /* arrived ahead of a hole (kept if there is room) */
    uint32_t ooo_dropped;           /* out of order and no room to keep it */
    uint32_t bad;                   /* short, checksum */
    uint32_t backlog_drops;         /* SYN to a full listener */
    uint32_t debug_drops;           /* dropped on purpose ("net tcp drop") */
    uint32_t timeouts;              /* connections given up on */
} tcp_stats_t;

void tcp_get_stats(tcp_stats_t *stats);

/* Loss test: drop every n-th TCP segment received (0 = none). */
void tcp_set_drop(uint32_t every);

#endif
