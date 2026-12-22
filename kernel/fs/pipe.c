#include "../include/pipe.h"
#include "../include/memory.h"
#include "../include/string.h"
#include "../include/cpu.h"
#include "../include/process.h"
#include "../include/poll.h"

pipe_t *pipe_create(void)
{
    pipe_t *pipe = kmalloc(sizeof(pipe_t));

    if (!pipe)
        return 0;

    memset(pipe, 0, sizeof(pipe_t));
    pipe->readers = 1;
    pipe->writers = 1;

    return pipe;
}

int pipe_read(pipe_t *pipe, void *buf, uint32_t len, int flags)
{
    uint32_t irq = irq_save();

    while (pipe->count == 0)
    {
        if (pipe->writers == 0 || pipe->shut)
        {
            irq_restore(irq);
            return 0;
        }

        if (flags & PIPE_NONBLOCK)
        {
            irq_restore(irq);
            return -EAGAIN;
        }

        if (wait_queue_sleep(&pipe->readable, 1) < 0)
        {
            irq_restore(irq);
            return -EINTR;
        }
    }

    uint32_t n = len < pipe->count ? len : pipe->count;

    for (uint32_t i = 0; i < n; i++)
        ((char *)buf)[i] = pipe->buf[(pipe->head + i) % PIPE_SIZE];

    if (!(flags & PIPE_PEEK))
    {
        pipe->head = (pipe->head + n) % PIPE_SIZE;
        pipe->count -= n;

        wait_queue_wake_all(&pipe->writable);
        poll_wake();
    }

    irq_restore(irq);

    return (int)n;
}

int pipe_write(pipe_t *pipe, const void *buf, uint32_t len, int flags)
{
    uint32_t irq = irq_save();
    uint32_t done = 0;
    int broken = 0;

    while (done < len)
    {
        if (pipe->readers == 0 || pipe->shut)
        {
            broken = 1;

            /*
             * Nobody will ever read this: like SIGPIPE, a user process
             * writing here ends (EXIT_PIPE) when its write() returns, so
             * "producer | head" does not keep the producer running.
             */
            process_t *self = process_current();

            if (!(flags & PIPE_NOSIGNAL) && self && self->type == PROCESS_USER && !self->killed)
            {
                self->killed = 1;
                self->kill_code = EXIT_PIPE;
            }
            break;
        }

        if (pipe->count == PIPE_SIZE)
        {
            if (flags & PIPE_NONBLOCK)
                break;

            if (wait_queue_sleep(&pipe->writable, 1) < 0)
                break;
            continue;
        }

        uint32_t space = PIPE_SIZE - pipe->count;
        uint32_t n = len - done < space ? len - done : space;
        uint32_t tail = (pipe->head + pipe->count) % PIPE_SIZE;

        for (uint32_t i = 0; i < n; i++)
            pipe->buf[(tail + i) % PIPE_SIZE] = ((const char *)buf)[done + i];

        pipe->count += n;
        done += n;

        wait_queue_wake_all(&pipe->readable);
        poll_wake();
    }

    irq_restore(irq);

    if (done > 0)
        return (int)done;

    if (broken)
        return -EPIPE;

    return (flags & PIPE_NONBLOCK) ? -EAGAIN : -EINTR;
}

int pipe_poll(pipe_t *pipe, int write_end)
{
    uint32_t flags = irq_save();
    int r = 0;

    if (write_end)
    {
        if (pipe->readers == 0 || pipe->shut)
            r = POLLERR;
        else if (pipe->count < PIPE_SIZE)
            r = POLLOUT;
    }
    else
    {
        if (pipe->count > 0)
            r |= POLLIN;

        if (pipe->writers == 0 || pipe->shut)
            r |= POLLIN | POLLHUP;      /* read returns 0 (end of file) */
    }

    irq_restore(flags);
    return r;
}

void pipe_shutdown(pipe_t *pipe)
{
    uint32_t flags = irq_save();

    pipe->shut = 1;

    wait_queue_wake_all(&pipe->readable);
    wait_queue_wake_all(&pipe->writable);
    poll_wake();

    irq_restore(flags);
}

void pipe_close(pipe_t *pipe, int write_end)
{
    uint32_t flags = irq_save();

    if (write_end)
        pipe->writers--;
    else
        pipe->readers--;

    /* Sleepers re-check: readers see EOF, writers see no readers. */
    wait_queue_wake_all(&pipe->readable);
    wait_queue_wake_all(&pipe->writable);
    poll_wake();

    int unused = pipe->readers == 0 && pipe->writers == 0;

    irq_restore(flags);

    if (unused)
        kfree(pipe);
}
