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

    /* nonblock (TCP): start connecting and return -EINPROGRESS instead of waiting. */
    int (*connect)(struct socket *so, uint32_t addr, uint16_t port, int nonblock);

    /* Sends payload nb (consumed) to addr:port. */
    int (*send)(struct socket *so, netbuf_t *nb, uint32_t addr, uint16_t port);

    /* Detaches the socket from the protocol (before it is freed). */
    void (*close)(struct socket *so);

    /*
     * Stream sockets (TCP) only; 0 for datagram protocols. send/recv move
     * bytes (blocking as the flags and SO_RCVTIMEO say); recv returns 0 at
     * end of stream. accept gives a new, already connected socket.
     */
    int (*listen)(struct socket *so, int backlog);
    int (*accept)(struct socket *so, struct socket **out, int nonblock);
    int (*shutdown)(struct socket *so, int how);
    int (*stream_send)(struct socket *so, const void *buf, uint32_t len, int flags);
    int (*stream_recv)(struct socket *so, void *buf, uint32_t len, int flags);
    uint32_t (*pending)(struct socket *so);

    /* POLLIN / POLLOUT / POLLERR / POLLHUP now; 0 = the datagram rule (sock_poll). */
    int (*poll)(struct socket *so);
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

    struct netdev *bound_dev;       /* kernel sockets (DHCP): only this interface's datagrams */

    struct socket *next;            /* the protocol's list */
    struct socket *all_next;        /* every socket (sock_get_info) */
    void *pcb;                      /* TCP: the connection (struct tcb) */
} socket_t;

int sock_create(int domain, int type, int protocol, socket_t **out);

/* For protocols: a zeroed socket_t (accept makes its new sockets with this). 0 if no memory. */
socket_t *sock_alloc(int type, int protocol, const sock_proto_t *proto);

/* Detaches from the protocol, drops queued data and frees so. */
void sock_close(socket_t *so);

int sock_bind(socket_t *so, uint32_t addr, uint16_t port);

/* nonblock: a TCP connect returns -EINPROGRESS at once; poll for POLLOUT, then SO_ERROR. */
int sock_connect(socket_t *so, uint32_t addr, uint16_t port, int nonblock);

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

/*
 * Stream sockets: -EOPNOTSUPP on others. accept waits for a connection
 * (SO_RCVTIMEO or nonblock: -EAGAIN).
 */
int sock_listen(socket_t *so, int backlog);
int sock_accept(socket_t *so, socket_t **out, int nonblock);
int sock_shutdown(socket_t *so, int how);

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

/*
 * For poll(): POLLIN (a datagram, an error, end of stream, a connection to
 * accept), POLLOUT (a send would not wait), POLLERR, POLLHUP.
 */
int sock_poll(socket_t *so);

/* One socket or TCP connection, for listing (netstat). */
typedef struct
{
    int type;                       /* SOCK_* */
    int protocol;                   /* IPPROTO_* */
    uint32_t local_addr, remote_addr;
    uint16_t local_port, remote_port;
    const char *state;              /* TCP state name, "" for others */
    uint32_t recv_queued, send_queued;
    const void *so;                 /* the socket (only to compare with open files), 0 = none */
} sock_info_t;

/*
 * index 0, 1, ...: TCP connections (tcp_get_conn) first, then the other
 * sockets. Returns 1 filled, 0 past the end.
 */
int sock_get_info(int index, sock_info_t *out);

#endif
