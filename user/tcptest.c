#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <roxy.h>

/*
 * tcptest: TCP through the socket API, over loopback (a forked child is
 * the other end) and, with eth0, to a web server.
 *
 * tcptest timeout          connect to 10.0.2.77 (nobody): ETIMEDOUT after ~31 s
 * tcptest serve <port> [n] echo server for n connections (test from the host via hostfwd)
 * tcptest get <host> <port> [path]   HTTP/1.0 GET, prints the reply
 * tcptest sink <port> [n]  reads n connections to the end, prints the byte count and a checksum
 */

static int failures;

static void check(const char *what, int ok)
{
    printf("%-56s %s\n", what, ok ? "ok" : "FAIL");

    if (!ok)
        failures++;
}

static struct sockaddr_in addr_of(const char *ip, int port)
{
    struct sockaddr_in a;

    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    inet_aton(ip, &a.sin_addr);
    return a;
}

#define SA(a) ((struct sockaddr *)&(a))

static int tcp_socket(void)
{
    return socket(AF_INET, SOCK_STREAM, 0);
}

static int listener(const char *ip, int port, int backlog)
{
    int fd = tcp_socket();
    struct sockaddr_in a = addr_of(ip, port);

    if (fd < 0 || bind(fd, SA(a), sizeof(a)) != 0 || listen(fd, backlog) != 0)
    {
        if (fd >= 0)
            close(fd);
        return -1;
    }

    return fd;
}

static int connect_to(const char *ip, int port)
{
    int fd = tcp_socket();
    struct sockaddr_in a = addr_of(ip, port);

    if (fd >= 0 && connect(fd, SA(a), sizeof(a)) != 0)
    {
        int e = errno;

        close(fd);
        errno = e;
        return -1;
    }

    return fd;
}

static void set_timeout(int fd, int ms)
{
    struct timeval tv;

    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
}

/* Reads until EOF or len bytes. Returns the count, or -1. */
static int read_all(int fd, void *buf, int len)
{
    int got = 0;

    while (got < len)
    {
        int n = (int)read(fd, (char *)buf + got, (size_t)(len - got));

        if (n < 0)
            return -1;

        if (n == 0)
            break;

        got += n;
    }

    return got;
}

static int wait_child(int pid)
{
    int status = -1;

    waitpid(pid, &status, 0);
    return status == -1 ? -1 : WEXITCODE(status);
}

/* The byte at position i of the bulk transfer pattern. */
static unsigned char pattern(unsigned int i)
{
    return (unsigned char)(i * 7 + (i >> 11));
}

static void test_basics(void)
{
    int fd = tcp_socket();
    int type = 0, one = 1;
    socklen_t len = sizeof(type);

    check("socket(SOCK_STREAM) is a descriptor", fd >= 0);
    check("SO_TYPE = SOCK_STREAM, TCP_NODELAY accepted",
          getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) == 0 && type == SOCK_STREAM &&
          setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) == 0);

    char c;

    errno = 0;
    check("read before connect -> ENOTCONN", read(fd, &c, 1) == -1 && errno == ENOTCONN);
    errno = 0;
    check("shutdown before connect -> ENOTCONN", shutdown(fd, SHUT_WR) == -1 && errno == ENOTCONN);

    struct sockaddr_in a = addr_of("127.0.0.1", 1);
    unsigned int t0 = uptime_ms();

    errno = 0;
    check("connect to a closed port -> ECONNREFUSED (RST) at once",
          connect(fd, SA(a), sizeof(a)) == -1 && errno == ECONNREFUSED && uptime_ms() - t0 < 500);
    close(fd);

    fd = tcp_socket();
    listen(fd, 1);

    struct sockaddr_in me;

    len = sizeof(me);
    getsockname(fd, SA(me), &len);
    check("listen without bind gets an ephemeral port", ntohs(me.sin_port) >= 49152);
    close(fd);

    int l = listener("127.0.0.1", 7000, 4);
    int l2 = tcp_socket();
    struct sockaddr_in same = addr_of("0.0.0.0", 7000);

    errno = 0;
    check("bind 127.0.0.1:7000 + listen; again -> EADDRINUSE",
          l >= 0 && bind(l2, SA(same), sizeof(same)) == -1 && errno == EADDRINUSE);
    close(l2);

    set_timeout(l, 200);
    t0 = uptime_ms();
    errno = 0;
    check("accept with SO_RCVTIMEO 200 ms -> EAGAIN",
          accept(l, 0, 0) == -1 && errno == EAGAIN && uptime_ms() - t0 >= 190);
    close(l);
}

static void test_echo(void)
{
    int l = listener("127.0.0.1", 7001, 4);
    int pid = fork();

    if (pid == 0)
    {
        int fd = connect_to("127.0.0.1", 7001);
        char buf[64];

        if (fd < 0)
            exit(1);

        write(fd, "hello, tcp", 10);

        int n = read_all(fd, buf, 10);

        close(fd);
        exit(n == 10 && memcmp(buf, "HELLO, TCP", 10) == 0 ? 0 : 2);
    }

    struct sockaddr_in peer, peer2, me;
    socklen_t len = sizeof(peer);
    int fd = accept(l, SA(peer), &len);

    check("accept a connection from a child",
          fd >= 0 && len == sizeof(peer) && peer.sin_addr.s_addr == htonl(INADDR_LOOPBACK) &&
          ntohs(peer.sin_port) >= 49152);

    len = sizeof(peer2);
    getpeername(fd, SA(peer2), &len);
    len = sizeof(me);
    getsockname(fd, SA(me), &len);
    check("getpeername = accept's address, getsockname = :7001",
          peer2.sin_port == peer.sin_port && ntohs(me.sin_port) == 7001);

    char buf[64];
    int n = read_all(fd, buf, 10);

    for (int i = 0; i < n; i++)
        if (buf[i] >= 'a' && buf[i] <= 'z')
            buf[i] = (char)(buf[i] - 32);

    write(fd, buf, (size_t)n);

    check("echo: 10 bytes in, upper-cased and back", n == 10 && wait_child(pid) == 0);

    n = (int)read(fd, buf, sizeof(buf));
    check("after the child closes, read -> 0 (end of stream)", n == 0);

    close(fd);
    close(l);
}

static void test_bulk(void)
{
    const unsigned int total = 1024 * 1024;
    int l = listener("127.0.0.1", 7002, 4);
    int pid = fork();

    if (pid == 0)
    {
        int fd = connect_to("127.0.0.1", 7002);
        static unsigned char block[8192];
        unsigned int sent = 0;

        if (fd < 0)
            exit(1);

        while (sent < total)
        {
            for (unsigned int i = 0; i < sizeof(block); i++)
                block[i] = pattern(sent + i);

            if (write(fd, block, sizeof(block)) != (int)sizeof(block))
                exit(2);

            sent += sizeof(block);
        }

        close(fd);
        exit(0);
    }

    int fd = accept(l, 0, 0);
    static unsigned char buf[3000];
    unsigned int got = 0, bad = 0, t0 = uptime_ms();

    for (;;)
    {
        int n = (int)read(fd, buf, sizeof(buf));

        if (n <= 0)
            break;

        for (int i = 0; i < n; i++)
            bad += buf[i] != pattern(got + (unsigned int)i);

        got += (unsigned int)n;
    }

    unsigned int ms = uptime_ms() - t0;

    printf("  (1 MB in %u ms, %u KB/s)\n", ms, ms ? total / ms : 0);
    check("1 MB through loopback, every byte in order, then EOF",
          got == total && bad == 0 && wait_child(pid) == 0);

    close(fd);
    close(l);
}

static void test_half_close(void)
{
    int l = listener("127.0.0.1", 7003, 4);
    int pid = fork();

    if (pid == 0)
    {
        int fd = connect_to("127.0.0.1", 7003);
        char buf[32];

        write(fd, "question", 8);
        shutdown(fd, SHUT_WR);

        errno = 0;
        int w = (int)write(fd, "x", 1);
        int epipe = w == -1 && errno == EPIPE;
        int n = read_all(fd, buf, sizeof(buf));

        close(fd);
        exit(epipe && n == 6 && memcmp(buf, "answer", 6) == 0 ? 0 : 1);
    }

    int fd = accept(l, 0, 0);
    char buf[32];
    int n = read_all(fd, buf, sizeof(buf));

    check("shutdown(SHUT_WR): the server reads the data, then EOF",
          n == 8 && memcmp(buf, "question", 8) == 0);

    write(fd, "answer", 6);
    close(fd);

    check("... still answers; the client reads it (and its write -> EPIPE)", wait_child(pid) == 0);
    close(l);
}

static void test_reset(void)
{
    int l = listener("127.0.0.1", 7004, 4);
    int pid = fork();

    if (pid == 0)
    {
        int fd = connect_to("127.0.0.1", 7004);

        write(fd, "unread", 6);
        sleep(1);                       /* the server closes without reading */

        char c;

        errno = 0;
        int n = (int)read(fd, &c, 1);
        int reset = n == -1 && errno == ECONNRESET;

        n = (int)read(fd, &c, 1);       /* reported once; then end of stream */
        close(fd);
        exit(reset && n == 0 ? 0 : 1);
    }

    int fd = accept(l, 0, 0);

    msleep(300);                        /* the data is here, unread */

    struct stat st;

    check("fstat: st_size = bytes waiting to be read", fstat(fd, &st) == 0 && st.st_size == 6);
    close(fd);

    check("close with unread data -> peer gets ECONNRESET", wait_child(pid) == 0);
    close(l);
}

static void test_backlog_and_order(void)
{
    int l = listener("127.0.0.1", 7005, 2);
    int pids[2];

    for (int i = 0; i < 2; i++)
    {
        pids[i] = fork();

        if (pids[i] == 0)
        {
            msleep(100 * i);            /* the first child connects first */

            int fd = connect_to("127.0.0.1", 7005);
            char c = (char)('A' + i);

            write(fd, &c, 1);
            read(fd, &c, 1);            /* until the server closes */
            close(fd);
            exit(0);
        }
    }

    msleep(500);                        /* both handshakes finish before any accept */

    int a = accept(l, 0, 0), b = accept(l, 0, 0);
    char ca = 0, cb = 0;

    read(a, &ca, 1);
    read(b, &cb, 1);
    check("two connections wait in the backlog, accepted in order", ca == 'A' && cb == 'B');

    close(a);
    close(b);
    wait_child(pids[0]);
    wait_child(pids[1]);
    close(l);
}

/* A reader that stops reading: the windows close; DONTWAIT stops with EAGAIN; reading opens them again. */
static void test_zero_window(void)
{
    int l = listener("127.0.0.1", 7006, 4);
    int pid = fork();

    if (pid == 0)
    {
        int fd = connect_to("127.0.0.1", 7006);
        static unsigned char buf[4096];
        unsigned int got = 0, bad = 0;

        sleep(1);                       /* let the sender fill everything */

        for (;;)
        {
            int n = (int)read(fd, buf, sizeof(buf));

            if (n <= 0)
                break;

            for (int i = 0; i < n; i++)
                bad += buf[i] != pattern(got + (unsigned int)i);

            got += (unsigned int)n;
        }

        close(fd);
        exit(bad ? 2 : (int)(got / 1024 % 250));
    }

    int fd = accept(l, 0, 0);
    static unsigned char block[1000];
    unsigned int sent = 0;
    int n;

    for (;;)
    {
        for (unsigned int i = 0; i < sizeof(block); i++)
            block[i] = pattern(sent + i);

        n = (int)send(fd, block, sizeof(block), MSG_DONTWAIT);

        if (n <= 0)
            break;

        sent += (unsigned int)n;
    }

    /* What fits: our send buffer plus the reader's receive buffer (its advertised window). */
    int sndbuf = 0, rcvbuf = 0;
    socklen_t optlen = sizeof(int);

    getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, &optlen);
    optlen = sizeof(int);
    getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, &optlen);

    unsigned int room = (unsigned int)(sndbuf + rcvbuf);

    printf("  (%u bytes accepted before EAGAIN; buffers %d + %d)\n", sent, sndbuf, rcvbuf);
    check("MSG_DONTWAIT on full windows -> EAGAIN at send + receive buffer",
          n == -1 && errno == EAGAIN && room > 0 && sent >= room - room / 16 &&
          sent <= room + 2048);

    /* Blocking writes go on as the reader drains (window updates, probes). */
    unsigned int target = 2 * room + 7 * 1024;

    while (sent < target)
    {
        unsigned int k = target - sent < sizeof(block) ? target - sent : sizeof(block);

        for (unsigned int i = 0; i < k; i++)
            block[i] = pattern(sent + i);

        n = (int)write(fd, block, k);

        if (n <= 0)
            break;

        sent += (unsigned int)n;
    }

    close(fd);

    int status = wait_child(pid);

    if (sent != target || status != (int)(target / 1024 % 250))
        printf("  (sent %u, reader exit %d, last write %d errno %d)\n", sent, status, n, errno);

    check("... then twice that arrives whole once the reader reads",
          sent == target && status == (int)(target / 1024 % 250));
    close(l);
}

static void test_web(void)
{
    struct netinfo ni;
    int have = 0;

    for (int i = 0; netinfo(i, &ni) == 0; i++)
        if (strcmp(ni.name, "eth0") == 0 && (ni.flags & NETIF_UP))
            have = 1;

    if (!have)
    {
        printf("%-56s skip\n", "HTTP GET from example.com (no eth0)");
        return;
    }

    struct hostent *he = gethostbyname("example.com");

    if (!he)
    {
        check("HTTP GET from example.com (DNS)", 0);
        return;
    }

    int fd = tcp_socket();
    struct sockaddr_in a;

    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(80);
    memcpy(&a.sin_addr, he->h_addr, 4);

    int ok = connect(fd, SA(a), sizeof(a)) == 0;
    const char *req = "GET / HTTP/1.0\r\nHost: example.com\r\nConnection: close\r\n\r\n";

    ok = ok && write(fd, req, strlen(req)) == (int)strlen(req);

    static char buf[16384];
    int n = ok ? read_all(fd, buf, sizeof(buf) - 1) : -1;

    if (n > 0)
        buf[n] = '\0';

    check("HTTP GET from example.com:80 over eth0",
          n > 12 && memcmp(buf, "HTTP/1.", 7) == 0 && strstr(buf, "Example Domain"));
    close(fd);
}

static int timeout_test(void)
{
    unsigned int t0 = uptime_ms();
    int fd = connect_to("10.0.2.77", 80);
    int e = errno;
    unsigned int s = (uptime_ms() - t0) / 1000;

    printf("connect to 10.0.2.77:80: %s after %u s\n", fd < 0 ? strerror(e) : "connected", s);
    return fd < 0 && e == ETIMEDOUT ? 0 : 1;
}

static int serve(int port, int count)
{
    int l = listener("0.0.0.0", port, 4);

    if (l < 0)
    {
        perror("tcptest: listen");
        return 1;
    }

    printf("echoing on TCP port %d for %d connection(s)\n", port, count);

    for (int i = 0; i < count; i++)
    {
        struct sockaddr_in peer;
        socklen_t len = sizeof(peer);
        int fd = accept(l, SA(peer), &len);
        static char buf[4096];
        unsigned int total = 0;
        int n;

        if (fd < 0)
        {
            perror("tcptest: accept");
            return 1;
        }

        printf("  connection from %s:%d\n", inet_ntoa(peer.sin_addr), ntohs(peer.sin_port));

        while ((n = (int)read(fd, buf, sizeof(buf))) > 0)
        {
            write(fd, buf, (size_t)n);
            total += (unsigned int)n;
        }

        printf("  closed after %u bytes%s\n", total, n < 0 ? " (error)" : "");
        close(fd);
    }

    close(l);
    return 0;
}

static int sink(int port, int count)
{
    int l = listener("0.0.0.0", port, 4);

    if (l < 0)
    {
        perror("tcptest: listen");
        return 1;
    }

    printf("reading TCP port %d for %d connection(s)\n", port, count);

    for (int i = 0; i < count; i++)
    {
        int fd = accept(l, 0, 0);
        static unsigned char buf[8192];
        unsigned int total = 0, sum = 0, t0 = uptime_ms();
        int n;

        while ((n = (int)read(fd, buf, sizeof(buf))) > 0)
        {
            for (int k = 0; k < n; k++)
                sum = sum * 31 + buf[k];

            total += (unsigned int)n;
        }

        unsigned int ms = uptime_ms() - t0;

        printf("  %u bytes, checksum %08x, %u ms%s\n", total, sum, ms, n < 0 ? " (error)" : "");
        close(fd);
    }

    close(l);
    return 0;
}

static int get(const char *host, int port, const char *path)
{
    struct addrinfo hints, *res;
    char service[8];

    memset(&hints, 0, sizeof(hints));
    hints.ai_socktype = SOCK_STREAM;
    snprintf(service, sizeof(service), "%d", port);

    int r = getaddrinfo(host, service, &hints, &res);

    if (r != 0)
    {
        fprintf(stderr, "tcptest: %s: %s\n", host, gai_strerror(r));
        return 1;
    }

    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);

    if (connect(fd, res->ai_addr, res->ai_addrlen) != 0)
    {
        perror("tcptest: connect");
        freeaddrinfo(res);
        return 1;
    }

    freeaddrinfo(res);

    char req[512];
    int len = snprintf(req, sizeof(req), "GET %s HTTP/1.0\r\nHost: %s\r\n\r\n", path, host);

    write(fd, req, (size_t)len);

    static char buf[4096];
    int n;

    while ((n = (int)read(fd, buf, sizeof(buf))) > 0)
        fwrite(buf, 1, (size_t)n, stdout);

    if (n < 0)
        perror("tcptest: read");

    close(fd);
    return n < 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "timeout") == 0)
        return timeout_test();

    if (argc > 2 && strcmp(argv[1], "serve") == 0)
        return serve(atoi(argv[2]), argc > 3 ? atoi(argv[3]) : 1);

    if (argc > 2 && strcmp(argv[1], "sink") == 0)
        return sink(atoi(argv[2]), argc > 3 ? atoi(argv[3]) : 1);

    if (argc > 3 && strcmp(argv[1], "get") == 0)
        return get(argv[2], atoi(argv[3]), argc > 4 ? argv[4] : "/");

    if (argc > 1)
    {
        fprintf(stderr, "usage: tcptest [timeout | serve <port> [n] | sink <port> [n] |"
                        " get <host> <port> [path]]\n");
        return 2;
    }

    test_basics();
    test_echo();
    test_bulk();
    test_half_close();
    test_reset();
    test_backlog_and_order();
    test_zero_window();
    test_web();

    printf("%d failure(s)\n", failures);
    return failures;
}
