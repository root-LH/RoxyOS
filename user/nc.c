#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>

/*
 * nc (netcat): standard input to a TCP or UDP peer, what it sends back to
 * standard output.
 *
 *   nc [-u] [-v] [-w secs] host port       connect
 *   nc -l [-u] [-v] [-w secs] [-p] port    wait for one peer (TCP: accept,
 *                                          UDP: the first datagram's sender)
 *
 * With no select/poll, a child process copies standard input to the
 * socket while this one copies the socket to standard output. At the end
 * of the input the child closes our sending side (TCP: FIN) and exits;
 * we stop at the peer's end of stream, then wait for the child to send
 * the rest of a file or pipe, or kill it if it is reading the console. -w: give up when nothing arrives for that many seconds (the
 * only way a UDP session ends besides Ctrl+C).
 */

static int verbose;

static int usage(void)
{
    fprintf(stderr, "usage: nc [-u] [-v] [-w secs] host port\n"
                    "       nc -l [-u] [-v] [-w secs] [-p] port\n");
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

static int open_client(const char *host, const char *port, int type)
{
    struct addrinfo hints, *res;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = type;

    int err = getaddrinfo(host, port, &hints, &res);

    if (err)
    {
        fprintf(stderr, "nc: %s: %s\n", host, gai_strerror(err));
        return -1;
    }

    struct sockaddr_in addr;

    memcpy(&addr, res->ai_addr, sizeof(addr));
    freeaddrinfo(res);

    int fd = socket(AF_INET, type, 0);

    if (fd < 0)
    {
        perror("nc: socket");
        return -1;
    }

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0)
    {
        fprintf(stderr, "nc: connect to %s port %s: %s\n", inet_ntoa(addr.sin_addr), port,
                strerror(errno));
        close(fd);
        return -1;
    }

    note("connected to", &addr);
    return fd;
}

static int open_server(int port, int type)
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

    if (verbose)
        fprintf(stderr, "nc: listening on 0.0.0.0:%d (%s)\n", port,
                type == SOCK_STREAM ? "tcp" : "udp");

    struct sockaddr_in peer;
    socklen_t len = sizeof(peer);

    if (type == SOCK_STREAM)
    {
        if (listen(fd, 1) < 0)
        {
            perror("nc: listen");
            close(fd);
            return -1;
        }

        int conn = accept(fd, (struct sockaddr *)&peer, &len);

        close(fd);

        if (conn < 0)
        {
            perror("nc: accept");
            return -1;
        }

        note("connection from", &peer);
        return conn;
    }

    /* UDP: wait for the first datagram (left queued) and talk to its sender only. */
    char c;

    if (recvfrom(fd, &c, 1, MSG_PEEK, (struct sockaddr *)&peer, &len) < 0 ||
        connect(fd, (struct sockaddr *)&peer, sizeof(peer)) < 0)
    {
        perror("nc: recvfrom");
        close(fd);
        return -1;
    }

    note("datagram from", &peer);
    return fd;
}

/* Child: standard input to the socket. */
static void send_input(int fd, int type)
{
    /* One UDP datagram per read: a line from the console, up to 1472 bytes otherwise. */
    static char buf[1472];

    for (;;)
    {
        int n = (int)read(STDIN_FILENO, buf, sizeof(buf));

        if (n < 0)
        {
            perror("nc: read");
            exit(1);
        }

        if (n == 0)
            break;

        if (write_all(fd, buf, n) < 0)
        {
            if (errno != EPIPE && errno != ECONNRESET)
                perror("nc: send");
            exit(1);
        }
    }

    if (type == SOCK_STREAM)
        shutdown(fd, SHUT_WR);

    exit(0);
}

int main(int argc, char **argv)
{
    int listen_mode = 0, type = SOCK_STREAM, wait_s = 0;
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

    int fd;

    if (listen_mode)
    {
        int port = nargs == 1 ? parse_port(args[0]) : -1;

        if (port < 0)
            return usage();

        fd = open_server(port, type);
    }
    else
    {
        if (nargs != 2 || parse_port(args[1]) < 0)
            return usage();

        fd = open_client(args[0], args[1], type);
    }

    if (fd < 0)
        return 1;

    if (wait_s)
    {
        struct timeval tv = { wait_s, 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    }

    fflush(stdout);

    pid_t child = fork();

    if (child < 0)
    {
        perror("nc: fork");
        return 1;
    }

    if (child == 0)
        send_input(fd, type);

    static char buf[4096];
    int status = 0;

    for (;;)
    {
        int n = (int)recv(fd, buf, sizeof(buf), 0);

        if (n == 0)
            break;

        if (n < 0)
        {
            if (errno == EAGAIN)
            {
                if (verbose)
                    fprintf(stderr, "nc: nothing for %d s, giving up\n", wait_s);
            }
            else if (errno != EINTR)
            {
                fprintf(stderr, "nc: %s\n", strerror(errno));
                status = 1;
            }
            break;
        }

        if (write_all(STDOUT_FILENO, buf, n) < 0)
        {
            status = 1;
            break;
        }
    }

    /*
     * The peer finished first. Input from a file or pipe still goes out
     * (it ends by itself); a child waiting for the console is stopped.
     */
    int code;

    if (isatty(STDIN_FILENO) && waitpid(child, &code, WNOHANG) == 0)
    {
        kill(child);
        waitpid(child, &code, 0);
    }
    else if (waitpid(child, &code, 0) == child && code != 0)
    {
        status = 1;
    }

    close(fd);
    return status;
}
