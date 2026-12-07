#include <poll.h>
#include <sys/select.h>
#include <errno.h>

/* poll() itself is a system call (syscall.S). */

int select(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds,
           struct timeval *timeout)
{
    struct pollfd pfd[POLL_MAX_FDS];
    int n = 0;

    if (nfds < 0 || nfds > FD_SETSIZE)
    {
        errno = EINVAL;
        return -1;
    }

    for (int fd = 0; fd < nfds; fd++)
    {
        short ev = 0;

        if (readfds && FD_ISSET(fd, readfds))
            ev |= POLLIN;

        if (writefds && FD_ISSET(fd, writefds))
            ev |= POLLOUT;

        if (exceptfds && FD_ISSET(fd, exceptfds))
            ev |= POLLPRI;

        if (!ev)
            continue;

        if (n == POLL_MAX_FDS)
        {
            errno = EINVAL;
            return -1;
        }

        pfd[n].fd = fd;
        pfd[n].events = ev;
        pfd[n].revents = 0;
        n++;
    }

    int ms = -1;

    if (timeout)
    {
        if (timeout->tv_sec < 0 || timeout->tv_usec < 0)
        {
            errno = EINVAL;
            return -1;
        }

        /* Rounded up, so a short wait does not become none; capped so it cannot overflow. */
        if (timeout->tv_sec > 2000000)
            ms = 2000000000;
        else
            ms = (int)timeout->tv_sec * 1000 + (int)((timeout->tv_usec + 999) / 1000);
    }

    int r = poll(pfd, (nfds_t)n, ms);

    if (r < 0)
        return -1;

    for (int i = 0; i < n; i++)
    {
        if (pfd[i].revents & POLLNVAL)
        {
            errno = EBADF;
            return -1;
        }
    }

    if (readfds)
        FD_ZERO(readfds);

    if (writefds)
        FD_ZERO(writefds);

    if (exceptfds)
        FD_ZERO(exceptfds);

    int count = 0;

    for (int i = 0; i < n; i++)
    {
        short ev = pfd[i].events, rev = pfd[i].revents;
        int fd = pfd[i].fd;

        /* An error or hang-up counts as ready: the read or write then reports it. */
        if ((ev & POLLIN) && (rev & (POLLIN | POLLHUP | POLLERR)))
        {
            FD_SET(fd, readfds);
            count++;
        }

        if ((ev & POLLOUT) && (rev & (POLLOUT | POLLERR)))
        {
            FD_SET(fd, writefds);
            count++;
        }

        if ((ev & POLLPRI) && (rev & POLLPRI))
        {
            FD_SET(fd, exceptfds);
            count++;
        }
    }

    return count;
}
