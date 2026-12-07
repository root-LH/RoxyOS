#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>

/*
 * nc (netcat): standard input to a TCP or UDP peer, what it sends back to
 * standard output.
 *
 *   nc [-u] [-v] [-w secs] host port       connect
 *   nc -l [-k] [-u] [-v] [-w secs] [-p] port
 *                                          wait for a peer (TCP: accept,
 *                                          UDP: the first datagram's sender);
 *                                          -k: TCP, take the next one after
 *   nc -z [-v] [-w secs] host port[-port]  only see which ports accept a
 *                                          connection (non-blocking connects)
 *
 * One process waits on both standard input and the socket with poll().
 * At the end of the input, TCP sends FIN and keeps reading until the peer
 * ends too. If the peer ends first, input from a file or pipe still goes
 * out; reading the console stops. -w: give up when nothing arrives for
 * that many seconds (the only way a UDP session ends besides Ctrl+C), or,
 * with -z, how long to wait for each port.
 *
 * The console is readable once a key is pressed, and read() then takes
 * the whole line, so what the peer sends meanwhile shows up after Enter.
 */

static int verbose;

static int usage(void)
{
    fprintf(stderr, "usage: nc [-u] [-v] [-w secs] host port\n"
                    "       nc -l [-k] [-u] [-v] [-w secs] [-p] port\n"
                    "       nc -z [-v] [-w secs] host port[-port]\n");
    return 2;
}

static int write_all(int fd, const char *buf, int len)
{
    while (len > 0)
    {
        int n = (int)write(fd, buf, (size_t)len);

        if (n <= 0)
            return -1;

        buf += n;
        len -= n;
    }

    return 0;
}

static void note(const char *what, const struct sockaddr_in *a)
{
    if (verbose)
        fprintf(stderr, "nc: %s %s:%u\n", what, inet_ntoa(a->sin_addr), ntohs(a->sin_port));
}

static int parse_port(const char *s)
{
    char *end;
    long v = strtol(s, &end, 10);

    return *s && !*end && v > 0 && v <= 65535 ? (int)v : -1;
}

static int resolve(const char *host, int type, struct sockaddr_in *out)
{
    struct addrinfo hints, *res;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = type;

    int err = getaddrinfo(host, 0, &hints, &res);

    if (err)
    {
        fprintf(stderr, "nc: %s: %s\n", host, gai_strerror(err));
        return -1;
    }

    memcpy(out, res->ai_addr, sizeof(*out));
    freeaddrinfo(res);
    return 0;
}

static int open_client(const char *host, int port, int type)
{
    struct sockaddr_in addr;

    if (resolve(host, type, &addr) != 0)
        return -1;

    addr.sin_port = htons((uint16_t)port);

    int fd = socket(AF_INET, type, 0);

    if (fd < 0)
    {
        perror("nc: socket");
        return -1;
    }

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0)
    {
        fprintf(stderr, "nc: connect to %s port %d: %s\n", inet_ntoa(addr.sin_addr), port,
                strerror(errno));
        close(fd);
        return -1;
    }

    note("connected to", &addr);
    return fd;
}

static int open_listener(int port, int type)
{
    int fd = socket(AF_INET, type, 0);

    if (fd < 0)
    {
        perror("nc: socket");
        return -1;
    }

    struct sockaddr_in addr;

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0)
    {
        fprintf(stderr, "nc: port %d: %s\n", port, strerror(errno));
        close(fd);
        return -1;
    }

    if (type == SOCK_STREAM && listen(fd, 1) < 0)
    {
        perror("nc: listen");
        close(fd);
        return -1;
    }

    if (verbose)
        fprintf(stderr, "nc: listening on 0.0.0.0:%d (%s)\n", port,
                type == SOCK_STREAM ? "tcp" : "udp");

    return fd;
}

/* The next peer on a listener: TCP accepts, UDP connects to the first datagram's sender. */
static int next_peer(int lfd, int type)
{
    struct sockaddr_in peer;
    socklen_t len = sizeof(peer);

    if (type == SOCK_STREAM)
    {
        int conn = accept(lfd, (struct sockaddr *)&peer, &len);

        if (conn < 0)
        {
            perror("nc: accept");
            return -1;
        }

        note("connection from", &peer);
        return conn;
    }

    /* The datagram stays queued: it is the first thing the session reads. */
    char c;

    if (recvfrom(lfd, &c, 1, MSG_PEEK, (struct sockaddr *)&peer, &len) < 0 ||
        connect(lfd, (struct sockaddr *)&peer, sizeof(peer)) < 0)
    {
        perror("nc: recvfrom");
        return -1;
    }

    note("datagram from", &peer);
    return lfd;
}

/*
 * Copies standard input to fd and fd to standard output until the peer
 * is done (and, for TCP, our input too). Returns 0, or 1 on an error.
 * *input_done says whether standard input reached its end (it stays so
 * for the next session with -k).
 */
static int session(int fd, int type, int wait_s, int *input_done)
{
    /* One UDP datagram per read: a line from the console, up to 1472 bytes otherwise. */
    static char buf[4096];
    int sent_fin = 0, status = 0;

    if (*input_done && type == SOCK_STREAM)
    {
        shutdown(fd, SHUT_WR);
        sent_fin = 1;
    }

    for (;;)
    {
        struct pollfd p[2] = {
            { fd, POLLIN, 0 },
            { *input_done ? -1 : STDIN_FILENO, POLLIN, 0 },
        };

        int r = poll(p, 2, wait_s ? wait_s * 1000 : -1);

        if (r < 0)
        {
            if (errno != EINTR)
                perror("nc: poll");
            return 1;
        }

        if (r == 0)
        {
            if (verbose)
                fprintf(stderr, "nc: nothing for %d s, giving up\n", wait_s);
            return 0;
        }

        if (p[1].revents)
        {
            int n = (int)read(STDIN_FILENO, buf, type == SOCK_DGRAM ? 1472 : sizeof(buf));

            if (n < 0)
            {
                perror("nc: read");
                return 1;
            }

            if (n == 0)
            {
                *input_done = 1;

                if (type == SOCK_STREAM && !sent_fin)
                {
                    shutdown(fd, SHUT_WR);
                    sent_fin = 1;
                }
            }
            else if (write_all(fd, buf, n) < 0)
            {
                if (errno != EPIPE && errno != ECONNRESET)
                    perror("nc: send");
                return 1;
            }
        }

        if (p[0].revents)
        {
            int n = (int)recv(fd, buf, sizeof(buf), 0);

            if (n < 0)
            {
                fprintf(stderr, "nc: %s\n", strerror(errno));
                return 1;
            }

            if (n == 0)
                break;                  /* TCP: the peer is done */

            if (write_all(STDOUT_FILENO, buf, n) < 0)
                return 1;
        }
    }

    /* The peer finished first: what a file or pipe still holds goes out; the console stops. */
    if (!*input_done && !isatty(STDIN_FILENO))
    {
        for (;;)
        {
            int n = (int)read(STDIN_FILENO, buf, sizeof(buf));

            if (n <= 0)
            {
                *input_done = n == 0;
                status = n < 0;
                break;
            }

            if (write_all(fd, buf, n) < 0)
                break;                  /* the peer closed its side entirely */
        }
    }

    return status;
}

/*
 * -z: a non-blocking connect to each port, all at once, then poll until
 * each succeeds, is refused, or the wait (-w, default 3 s) runs out.
 */
static int scan(const char *host, const char *ports, int wait_s)
{
    struct sockaddr_in addr;
    char *dash;
    int first = (int)strtol(ports, &dash, 10), last = first;

    if (*dash == '-')
        last = (int)strtol(dash + 1, &dash, 10);

    if (*dash || first < 1 || last > 65535 || last < first || last - first >= POLL_MAX_FDS)
    {
        fprintf(stderr, "nc: bad port range (at most %d ports at once)\n", POLL_MAX_FDS);
        return 2;
    }

    if (resolve(host, SOCK_STREAM, &addr) != 0)
        return 1;

    int count = last - first + 1;
    struct pollfd p[POLL_MAX_FDS];
    int open_ports = 0, pending = 0;

    /* A process has 16 descriptors: scan in batches that fit. */
    for (int base = 0; base < count; base += 12)
    {
        int n = count - base < 12 ? count - base : 12;

        pending = 0;

        for (int i = 0; i < n; i++)
        {
            int port = first + base + i;
            int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);

            p[i].fd = -1;
            p[i].events = POLLOUT;
            p[i].revents = 0;

            if (fd < 0)
            {
                perror("nc: socket");
                continue;
            }

            addr.sin_port = htons((uint16_t)port);

            int r = connect(fd, (struct sockaddr *)&addr, sizeof(addr));

            if (r == 0 || errno == EINPROGRESS)
            {
                p[i].fd = fd;
                pending++;
            }
            else
            {
                if (verbose)
                    fprintf(stderr, "nc: %s port %d: %s\n", host, port, strerror(errno));
                close(fd);
            }
        }

        unsigned int deadline = uptime_ms() + (unsigned int)(wait_s ? wait_s : 3) * 1000;

        while (pending > 0)
        {
            int left = (int)(deadline - uptime_ms());

            if (left <= 0 || poll(p, (nfds_t)n, left) <= 0)
                break;

            for (int i = 0; i < n; i++)
            {
                if (p[i].fd < 0 || !p[i].revents)
                    continue;

                int port = first + base + i;
                int err = 0;
                socklen_t len = sizeof(err);

                getsockopt(p[i].fd, SOL_SOCKET, SO_ERROR, &err, &len);

                if (err == 0)
                {
                    printf("Connection to %s port %d [tcp] succeeded!\n", host, port);
                    open_ports++;
                }
                else if (verbose)
                {
                    fprintf(stderr, "nc: %s port %d: %s\n", host, port, strerror(err));
                }

                close(p[i].fd);
                p[i].fd = -1;
                pending--;
            }
        }

        for (int i = 0; i < n; i++)
        {
            if (p[i].fd >= 0)
            {
                if (verbose)
                    fprintf(stderr, "nc: %s port %d: timed out\n", host, first + base + i);
                close(p[i].fd);
            }
        }
    }

    return open_ports ? 0 : 1;
}

int main(int argc, char **argv)
{
    int listen_mode = 0, keep = 0, zero_io = 0, type = SOCK_STREAM, wait_s = 0;
    const char *args[2];
    int nargs = 0;

    for (int i = 1; i < argc; i++)
    {
        const char *a = argv[i];

        if (a[0] != '-' || !a[1])
        {
            if (nargs == 2)
                return usage();

            args[nargs++] = a;
            continue;
        }

        for (const char *f = a + 1; *f; f++)
        {
            switch (*f)
            {
                case 'l': listen_mode = 1; break;
                case 'k': keep = 1; break;
                case 'z': zero_io = 1; break;
                case 'u': type = SOCK_DGRAM; break;
                case 'v': verbose = 1; break;
                case 'p': break;                    /* nc -l -p port, as traditional netcat */

                case 'w':
                    if (f[1] || i + 1 >= argc || (wait_s = atoi(argv[++i])) <= 0)
                        return usage();
                    break;

                default:
                    return usage();
            }
        }
    }

    if (zero_io)
    {
        if (listen_mode || type != SOCK_STREAM || nargs != 2)
            return usage();

        return scan(args[0], args[1], wait_s);
    }

    if (keep && (!listen_mode || type != SOCK_STREAM))
        return usage();

    fflush(stdout);

    int input_done = 0;

    if (!listen_mode)
    {
        if (nargs != 2 || parse_port(args[1]) < 0)
            return usage();

        int fd = open_client(args[0], parse_port(args[1]), type);

        if (fd < 0)
            return 1;

        int status = session(fd, type, wait_s, &input_done);

        close(fd);
        return status;
    }

    int port = nargs == 1 ? parse_port(args[0]) : -1;

    if (port < 0)
        return usage();

    int lfd = open_listener(port, type);

    if (lfd < 0)
        return 1;

    int status;

    do
    {
        int fd = next_peer(lfd, type);

        if (fd < 0)
        {
            status = 1;
            break;
        }

        status = session(fd, type, wait_s, &input_done);

        if (fd != lfd)
            close(fd);
    } while (keep);

    close(lfd);
    return status;
}
