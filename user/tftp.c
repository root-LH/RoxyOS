#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <roxy.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>

/*
 * tftp [-s server] [-b blksize] get remote [local]
 * Reads a file from a TFTP server (RFC 1350, octet mode) with the blksize
 * and tsize options (RFC 2347/2348/2349); a server that ignores them
 * sends 512-byte blocks. The default server is the default gateway: on
 * QEMU's user network that is SLIRP's built-in TFTP server, which serves
 * the host directory given with -netdev user,tftp=... (make run: build/tftp).
 */

#define TFTP_PORT     69
#define OP_RRQ        1
#define OP_DATA       3
#define OP_ACK        4
#define OP_ERROR      5
#define OP_OACK       6

#define BLKSIZE_MAX   1468      /* 1472-byte UDP payload, our largest */
#define BLKSIZE_WANT  1428      /* what SLIRP allows at most */
#define TIMEOUT_MS    1000
#define RETRIES       5

static int usage(void)
{
    fprintf(stderr, "usage: tftp [-s server] [-b blksize] get remote [local]\n");
    return 2;
}

static uint16_t be16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

/* The first interface's default gateway, 0 if none. */
static uint32_t default_gateway(void)
{
    struct netinfo n;

    for (int i = 0; netinfo(i, &n) == 0; i++)
    {
        const uint8_t *g = n.gateway;

        if (g[0] | g[1] | g[2] | g[3])
            return htonl((uint32_t)g[0] << 24 | (uint32_t)g[1] << 16 | (uint32_t)g[2] << 8 | g[3]);
    }

    return 0;
}

static int resolve(const char *host, struct in_addr *out)
{
    struct addrinfo hints, *res;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;

    int err = getaddrinfo(host, 0, &hints, &res);

    if (err)
    {
        fprintf(stderr, "tftp: %s: %s\n", host, gai_strerror(err));
        return -1;
    }

    *out = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
    freeaddrinfo(res);
    return 0;
}

/* Appends "name\0value\0"; returns the new length, or -1 if it does not fit. */
static int put_string(uint8_t *buf, int len, int size, const char *s)
{
    int n = (int)strlen(s) + 1;

    if (len + n > size)
        return -1;

    memcpy(buf + len, s, (size_t)n);
    return len + n;
}

static int write_all(int fd, const uint8_t *buf, int len)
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

/* OACK: name\0value\0 pairs. Takes the blksize and tsize the server agreed to. */
static int parse_oack(const uint8_t *p, int len, int *blksize, long *tsize)
{
    const char *s = (const char *)p;
    const char *end = s + len;

    while (s < end)
    {
        const char *name = s;
        const char *nul = memchr(s, 0, (size_t)(end - s));

        if (!nul)
            return -1;

        const char *value = nul + 1;
        nul = value < end ? memchr(value, 0, (size_t)(end - value)) : 0;

        if (!nul)
            return -1;

        if (strcasecmp(name, "blksize") == 0)
            *blksize = atoi(value);
        else if (strcasecmp(name, "tsize") == 0)
            *tsize = atol(value);

        s = nul + 1;
    }

    return *blksize >= 8 && *blksize <= BLKSIZE_MAX ? 0 : -1;
}

int main(int argc, char **argv)
{
    const char *server = 0;
    int want_blksize = BLKSIZE_WANT;
    const char *args[3];
    int nargs = 0;

    for (int i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "-s") == 0 && i + 1 < argc)
            server = argv[++i];
        else if (strcmp(argv[i], "-b") == 0 && i + 1 < argc)
            want_blksize = atoi(argv[++i]);
        else if (argv[i][0] == '-' || nargs == 3)
            return usage();
        else
            args[nargs++] = argv[i];
    }

    if (nargs < 2 || strcmp(args[0], "get") != 0 || want_blksize < 8 || want_blksize > BLKSIZE_MAX)
        return usage();

    const char *remote = args[1];
    const char *local = nargs == 3 ? args[2] : strrchr(remote, '/') ? strrchr(remote, '/') + 1 : remote;

    if (!*local)
        return usage();

    struct sockaddr_in to;

    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons(TFTP_PORT);

    if (server)
    {
        if (resolve(server, &to.sin_addr) < 0)
            return 1;
    }
    else if (!(to.sin_addr.s_addr = default_gateway()))
    {
        fprintf(stderr, "tftp: no default gateway; give the server with -s\n");
        return 1;
    }

    int fd = socket(AF_INET, SOCK_DGRAM, 0);

    if (fd < 0)
    {
        perror("tftp: socket");
        return 1;
    }

    struct timeval tv = { 0, TIMEOUT_MS * 1000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    /* Read request, with options unless the server turned them down (then plain). */
    static uint8_t req[516];
    int use_options = want_blksize != 512;

restart:;
    int rlen = 2;

    put16(req, OP_RRQ);
    rlen = put_string(req, rlen, sizeof(req), remote);
    rlen = rlen < 0 ? -1 : put_string(req, rlen, sizeof(req), "octet");

    if (use_options && rlen > 0)
    {
        char v[8];

        snprintf(v, sizeof(v), "%d", want_blksize);
        rlen = put_string(req, rlen, sizeof(req), "blksize");
        rlen = rlen < 0 ? -1 : put_string(req, rlen, sizeof(req), v);
        rlen = rlen < 0 ? -1 : put_string(req, rlen, sizeof(req), "tsize");
        rlen = rlen < 0 ? -1 : put_string(req, rlen, sizeof(req), "0");
    }

    if (rlen < 0)
    {
        fprintf(stderr, "tftp: file name too long\n");
        return 1;
    }

    int out = -1;
    int blksize = 512;
    long tsize = -1;
    uint16_t expect = 1;            /* next block */
    unsigned long done = 0;
    int peer_known = 0;
    struct sockaddr_in peer;
    static uint8_t pkt[4 + BLKSIZE_MAX];
    uint8_t ack[4];
    const uint8_t *last = req;      /* resent on timeout */
    int last_len = rlen;
    int tries = 0;
    unsigned start = uptime_ms();

    if (sendto(fd, req, (size_t)rlen, 0, (struct sockaddr *)&to, sizeof(to)) < 0)
    {
        fprintf(stderr, "tftp: %s: %s\n", inet_ntoa(to.sin_addr), strerror(errno));
        return 1;
    }

    for (;;)
    {
        struct sockaddr_in from;
        socklen_t flen = sizeof(from);
        int n = (int)recvfrom(fd, pkt, sizeof(pkt), 0, (struct sockaddr *)&from, &flen);

        if (n < 0)
        {
            if (errno != EAGAIN)
            {
                fprintf(stderr, "tftp: %s\n", strerror(errno));
                goto fail;
            }

            if (++tries > RETRIES)
            {
                fprintf(stderr, "tftp: %s: no answer\n", inet_ntoa(to.sin_addr));
                goto fail;
            }

            if (peer_known)
                send(fd, last, (size_t)last_len, 0);
            else
                sendto(fd, last, (size_t)last_len, 0, (struct sockaddr *)&to, sizeof(to));

            continue;
        }

        /* The server answers from a new port (its transfer ID), then only from that. */
        if (!peer_known)
        {
            if (from.sin_addr.s_addr != to.sin_addr.s_addr || n < 4)
                continue;

            peer = from;
            peer_known = 1;
            connect(fd, (struct sockaddr *)&peer, sizeof(peer));
        }

        int op = be16(pkt);

        if (op == OP_ERROR && n >= 4)
        {
            int code = be16(pkt + 2);

            pkt[n < (int)sizeof(pkt) ? n : (int)sizeof(pkt) - 1] = 0;

            /* 8: option negotiation refused; ask again without options. */
            if (code == 8 && use_options && expect == 1)
            {
                use_options = 0;
                peer_known = 0;
                close(fd);
                fd = socket(AF_INET, SOCK_DGRAM, 0);
                setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
                goto restart;
            }

            fprintf(stderr, "tftp: %s: %s (error %d)\n", remote,
                    n > 4 && pkt[4] ? (char *)pkt + 4 : "transfer failed", code);
            goto fail;
        }

        if (op == OP_OACK && expect == 1 && done == 0)
        {
            if (parse_oack(pkt + 2, n - 2, &blksize, &tsize) < 0)
            {
                fprintf(stderr, "tftp: bad option acknowledgment\n");
                goto fail;
            }

            put16(ack, OP_ACK);
            put16(ack + 2, 0);
            last = ack;
            last_len = 4;
            tries = 0;
            send(fd, ack, 4, 0);
            continue;
        }

        if (op != OP_DATA || n < 4)
            continue;

        uint16_t block = be16(pkt + 2);
        int len = n - 4;

        /* A block we already have: our ACK was lost, send it again. */
        if (block != expect)
        {
            if (block == (uint16_t)(expect - 1) && last == ack)
                send(fd, ack, 4, 0);

            continue;
        }

        if (len > blksize)
            continue;

        if (out < 0)
        {
            out = open(local, O_WRONLY | O_CREAT | O_TRUNC);

            if (out < 0)
            {
                fprintf(stderr, "tftp: %s: %s\n", local, strerror(errno));
                goto fail;
            }
        }

        if (write_all(out, pkt + 4, len) < 0)
        {
            fprintf(stderr, "tftp: %s: %s\n", local, strerror(errno));
            goto fail;
        }

        done += (unsigned long)len;
        put16(ack, OP_ACK);
        put16(ack + 2, block);
        last = ack;
        last_len = 4;
        tries = 0;
        send(fd, ack, 4, 0);
        expect++;

        /* A short block is the last one. */
        if (len < blksize)
            break;
    }

    /* An empty file has no DATA before the end; make sure it exists. */
    if (out < 0)
        out = open(local, O_WRONLY | O_CREAT | O_TRUNC);

    if (out >= 0)
        close(out);

    close(fd);

    unsigned ms = uptime_ms() - start;

    printf("Received %lu bytes in %u.%03u s", done, ms / 1000, ms % 1000);

    if (ms)
        printf(" (%lu KB/s)", (unsigned long)((unsigned long long)done * 1000 / ms / 1024));

    printf(", block size %d\n", blksize);

    if (tsize >= 0 && (unsigned long)tsize != done)
    {
        fprintf(stderr, "tftp: warning: server announced %ld bytes\n", tsize);
        return 1;
    }

    return 0;

fail:
    if (out >= 0)
    {
        close(out);
        unlink(local);
    }

    close(fd);
    return 1;
}
