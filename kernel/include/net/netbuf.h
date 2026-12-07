#ifndef NET_NETBUF_H
#define NET_NETBUF_H

#include "../types.h"

struct netdev;

/*
 * One packet. The bytes live in buf; [data, data + len) is the part the
 * current layer sees. Sending, each layer prepends its header with
 * netbuf_push into the headroom; receiving, each layer strips its header
 * with netbuf_pull before handing the rest up.
 */
#define NETBUF_SIZE     2048
#define NETBUF_HEADROOM 128     /* Ethernet + IPv4 + TCP headers, with options */

/* Most buffers that may exist at once (a flood cannot eat the heap). */
#define NETBUF_MAX      512

/* Largest buffer netbuf_alloc_size gives: a whole IPv4 datagram with headroom. */
#define NETBUF_LARGE_MAX (65536 + NETBUF_HEADROOM)

typedef struct netbuf
{
    struct netbuf *next;        /* queue link */
    struct netdev *dev;         /* received on / to send through */
    uint16_t protocol;          /* EtherType of the payload (host order) */
    uint16_t port;              /* sockets: sender of a queued datagram (host order) */
    uint32_t addr;
    uint8_t *data;
    uint32_t len;
    uint8_t *head;              /* start of the storage: buf, or ext for a large buffer */
    uint32_t size;              /* bytes at head */
    uint8_t *ext;               /* netbuf_alloc_size: separately allocated storage, else 0 */
    uint8_t buf[NETBUF_SIZE];
} netbuf_t;

/* An empty buffer with NETBUF_HEADROOM in front, or 0 (no memory / NETBUF_MAX). Any context. */
netbuf_t *netbuf_alloc(void);

/*
 * Same, with room for at least `payload` bytes after the headroom (up to
 * NETBUF_LARGE_MAX in all): reassembled IP datagrams, large UDP datagrams
 * before they are fragmented. Small sizes give an ordinary buffer.
 */
netbuf_t *netbuf_alloc_size(uint32_t payload);
void netbuf_free(netbuf_t *nb);

/* Prepends n bytes; returns the new start, or 0 if the headroom is too small. */
void *netbuf_push(netbuf_t *nb, uint32_t n);

/* Removes n bytes from the front; returns their start, or 0 if len < n. */
void *netbuf_pull(netbuf_t *nb, uint32_t n);

/* Appends n bytes; returns where they go, or 0 if they do not fit. */
void *netbuf_put(netbuf_t *nb, uint32_t n);

/* Cuts the packet to len bytes (no-op if it is already shorter). */
void netbuf_trim(netbuf_t *nb, uint32_t len);

uint32_t netbuf_headroom(const netbuf_t *nb);
uint32_t netbuf_tailroom(const netbuf_t *nb);

/* Buffers allocated now / most at once / allocations refused. */
typedef struct
{
    uint32_t in_use;
    uint32_t peak;
    uint32_t cached;
    uint32_t failed;
} netbuf_stats_t;

void netbuf_get_stats(netbuf_stats_t *stats);

/* FIFO of buffers. Every operation is safe from IRQ handlers. */
typedef struct
{
    netbuf_t *head;
    netbuf_t *tail;
    uint32_t count;
} netbuf_queue_t;

#define NETBUF_QUEUE_INIT { 0, 0, 0 }

void netbuf_enqueue(netbuf_queue_t *q, netbuf_t *nb);
netbuf_t *netbuf_dequeue(netbuf_queue_t *q);

/* Frees everything in q. */
void netbuf_queue_purge(netbuf_queue_t *q);

#endif
