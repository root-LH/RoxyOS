#ifndef NET_SOCKET_H
#define NET_SOCKET_H

#include "../types.h"
#include "../wait.h"
#include "netbuf.h"

/*
 * Kernel side of the BSD socket API. A socket lives behind one file_t
 * (FILE_SOCKET), so read/write/close/dup/fork work on it like on a pipe;
 * it is freed when the last descriptor is closed.
 *
 * Addresses and ports are host order here; the system call layer
 * converts struct sockaddr_in. Every function returns 0 / a count, or
 * -errno.
 */

/* Datagrams waiting to be read; more are dropped. */
#define SOCK_RCVBUF       (64 * 1024)

struct socket;

/* What a protocol (UDP, raw ICMP) does for its sockets. */
typedef struct
{
    /* A new socket of this protocol (may be 0). */
    void (*attach)(struct socket *so);

    int (*bind)(struct socket *so, uint32_t addr, uint16_t port);
    int (*connect)(struct socket *so, uint32_t addr, uint16_t port);

    /* Sends payload nb (consumed) to addr:port. */
    int (*send)(struct socket *so, netbuf_t *nb, uint32_t addr, uint16_t port);

    /* Detaches the socket from the protocol (before it is freed). */
    void (*close)(struct socket *so);
} sock_proto_t;

typedef struct socket
{
    int type;                       /* SOCK_DGRAM / SOCK_RAW */
    int protocol;                   /* IPPROTO_UDP / IPPROTO_ICMP */
    const sock_proto_t *proto;

    uint32_t local_addr;            /* 0 = any */
    uint16_t local_port;            /* 0 = not bound */
    uint16_t remote_port;
    uint32_t remote_addr;
    int connected;

    int error;                      /* pending -errno, reported once (SO_ERROR, recv) */
    int broadcast;                  /* SO_BROADCAST */
    uint8_t ttl;                    /* IP_TTL, 0 = default */
    uint32_t rcv_timeout;           /* ticks, 0 = wait forever */

    netbuf_queue_t rx;              /* datagrams; nb->addr/port = sender */
    uint32_t rx_bytes;
    wait_queue_t readable;

    struct socket *next;            /* the protocol's list */
} socket_t;

int sock_create(int domain, int type, int protocol, socket_t **out);

/* Detaches from the protocol, drops queued data and frees so. */
void sock_close(socket_t *so);

int sock_bind(socket_t *so, uint32_t addr, uint16_t port);
int sock_connect(socket_t *so, uint32_t addr, uint16_t port);

/* to = 0: the connected peer. Returns len. */
int sock_sendto(socket_t *so, const void *buf, uint32_t len, int flags,
                const uint32_t *to_addr, const uint16_t *to_port);

/*
 * Waits for a datagram (MSG_DONTWAIT / SO_RCVTIMEO: -EAGAIN) and copies up
 * to len bytes of it; the rest of a longer datagram is discarded unless
 * MSG_PEEK. from_* may be 0. Returns the bytes copied.
 */
int sock_recvfrom(socket_t *so, void *buf, uint32_t len, int flags,
                  uint32_t *from_addr, uint16_t *from_port);

int sock_getname(socket_t *so, int peer, uint32_t *addr, uint16_t *port);

/* Options take and return ints, except SO_RCVTIMEO/SO_SNDTIMEO (two ints: seconds, microseconds). */
int sock_setsockopt(socket_t *so, int level, int name, const void *value, uint32_t len);
int sock_getsockopt(socket_t *so, int level, int name, void *value, uint32_t *len);

/*
 * For protocols (netd): queues a received datagram for so, with its
 * sender in nb->addr/port. Drops it if the queue is full. Consumes nb.
 * Returns 0 if queued, -1 if dropped.
 */
int sock_queue_rx(socket_t *so, netbuf_t *nb);

/* For protocols: records an asynchronous error (e.g. -ECONNREFUSED) and wakes readers. */
void sock_set_error(socket_t *so, int err);

/* Bytes waiting (fstat st_size). */
uint32_t sock_pending(socket_t *so);

#endif
