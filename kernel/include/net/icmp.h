#ifndef NET_ICMP_H
#define NET_ICMP_H

#include "../types.h"
#include "ipv4.h"

/* ICMP (RFC 792) */
#define ICMP_ECHO_REPLY      0
#define ICMP_DEST_UNREACH    3
#define ICMP_ECHO_REQUEST    8
#define ICMP_TIME_EXCEEDED   11

/* Destination unreachable codes */
#define ICMP_NET_UNREACH     0
#define ICMP_HOST_UNREACH    1
#define ICMP_PROTO_UNREACH   2
#define ICMP_PORT_UNREACH    3
#define ICMP_FRAG_NEEDED     4

/* Codes for ICMP_TIME_EXCEEDED */
#define ICMP_TTL_EXCEEDED       0
#define ICMP_FRAG_TIME_EXCEEDED 1

#define ICMP_HLEN            8

void icmp_init(void);

/*
 * Reports a problem with a received datagram to its sender: the reply
 * quotes the IP header (ip->header) and the first 8 bytes of payload.
 * Not sent for broadcasts or in answer to ICMP errors. Returns 0 or -errno.
 */
int icmp_send_error(const ipv4_meta_t *ip, const uint8_t *payload, uint32_t payload_len,
                    uint8_t type, uint8_t code);

/* "Destination unreachable" etc. as text (codes above). */
const char *icmp_error_name(uint8_t type, uint8_t code);

/* Outcome of one icmp_ping. */
typedef struct
{
    uint32_t from;                  /* who answered */
    uint32_t rtt_ms;
    uint32_t bytes;                 /* ICMP payload in the reply */
    uint8_t ttl;
    uint8_t error_type;             /* 0: echo reply; else the ICMP error that came back */
    uint8_t error_code;
} icmp_ping_result_t;

/*
 * Sends one echo request with `size` payload bytes to dst and waits up to
 * timeout_ticks for its reply (or an ICMP error about it). Thread
 * context, one ping at a time. Returns 0 with *res filled in (check
 * res->error_type), -ETIMEDOUT, -EINTR if killed, or a send error.
 */
int icmp_ping(uint32_t dst, uint16_t seq, uint32_t size, uint32_t timeout_ticks,
              icmp_ping_result_t *res);

/* Copies an arriving ICMP datagram to every matching raw ICMP socket (kernel/net/raw.c). */
void raw_icmp_deliver(const ipv4_meta_t *ip, const netbuf_t *nb);

typedef struct
{
    uint32_t received;
    uint32_t bad;                   /* short / checksum */
    uint32_t echo_requests;         /* received */
    uint32_t echo_replies_sent;
    uint32_t echo_replies;          /* received */
    uint32_t errors_received;
    uint32_t errors_sent;
} icmp_stats_t;

void icmp_get_stats(icmp_stats_t *stats);

#endif
