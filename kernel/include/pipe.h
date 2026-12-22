#ifndef PIPE_H
#define PIPE_H

#include "types.h"
#include "wait.h"

#define PIPE_SIZE 4096

/*
 * A one-way byte channel between processes (a ring buffer). Readers sleep
 * while it is empty, writers while it is full. Once every write end is
 * closed, reads return 0 (end of file); once every read end is closed,
 * writes fail.
 */
typedef struct pipe
{
    char buf[PIPE_SIZE];
    uint32_t head;      /* next byte to read */
    uint32_t count;     /* bytes in buf */
    int readers;        /* open read ends (file_t, not descriptors) */
    int writers;
    int shut;           /* shutdown() on a socket pair: no more writes, reads drain it */
    wait_queue_t readable;
    wait_queue_t writable;
} pipe_t;

/* A new pipe with one read and one write end open. */
pipe_t *pipe_create(void);

/* flags of pipe_read and pipe_write */
#define PIPE_NONBLOCK 1     /* -EAGAIN instead of waiting */
#define PIPE_PEEK     2     /* read: leave the data in the pipe */
#define PIPE_NOSIGNAL 4     /* write: with no readers only -EPIPE, the writer is not ended */

/* Blocks until data (or EOF). Returns bytes read, 0 at EOF, -EINTR if killed. */
int pipe_read(pipe_t *pipe, void *buf, uint32_t len, int flags);

/*
 * Blocks until all of buf fits. Returns len, or a short count / -EPIPE
 * when the readers go away / -EINTR when the writer is killed. PIPE_NONBLOCK:
 * writes what fits and returns that count, -EAGAIN if nothing did.
 */
int pipe_write(pipe_t *pipe, const void *buf, uint32_t len, int flags);

/* POLLIN / POLLOUT / POLLHUP / POLLERR for one end. */
int pipe_poll(pipe_t *pipe, int write_end);

/* Ends the traffic without closing an end: writers get -EPIPE, readers EOF after what is left. */
void pipe_shutdown(pipe_t *pipe);

/* Closes one end; the pipe is freed with its last end. Never sleeps. */
void pipe_close(pipe_t *pipe, int write_end);

#endif
