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
#include <arpa/inet.h>
#include <roxy.h>

/*
 * udptest: UDP and raw ICMP sockets through the socket API.
 * udptest echo <port> [n]: answer n datagrams on <port> (for a test from the host).
 */

static int failures;

static void check(const char *what, int ok)
{
    printf("%-52s %s\n", what, ok ? "ok" : "FAIL");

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

static int udp_socket(void)
{
    return socket(AF_INET, SOCK_DGRAM, 0);
}

static int bound_socket(const char *ip, int port)
{
    int fd = udp_socket();
    struct sockaddr_in a = addr_of(ip, port);

    if (fd >= 0 && bind(fd, SA(a), sizeof(a)) != 0)
    {
        close(fd);
        return -1;
    }

    return fd;
}

static int set_timeout_ms(int fd, int ms)
{
    struct timeval tv = { ms / 1000, (ms % 1000) * 1000 };

    return setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
}

static int local_port(int fd)
{
    struct sockaddr_in a;
    socklen_t len = sizeof(a);

    return getsockname(fd, SA(a), &len) == 0 ? ntohs(a.sin_port) : -1;
}

static void test_create(void)
{
    check("socket(AF_UNIX) -> EAFNOSUPPORT",
          socket(1, SOCK_DGRAM, 0) == -1 && errno == EAFNOSUPPORT);
    check("socket(SOCK_STREAM, IPPROTO_UDP) -> EPROTONOSUPPORT",
          socket(AF_INET, SOCK_STREAM, IPPROTO_UDP) == -1 && errno == EPROTONOSUPPORT);
    check("socket(SOCK_RAW, IPPROTO_UDP) -> EPROTONOSUPPORT",
          socket(AF_INET, SOCK_RAW, IPPROTO_UDP) == -1 && errno == EPROTONOSUPPORT);

    int fd = udp_socket();
    struct stat st;
    int type = 0;
    socklen_t len = sizeof(type);

    check("socket(SOCK_DGRAM) is a file descriptor", fd >= 3);
    check("fstat: S_IFSOCK", fstat(fd, &st) == 0 && S_ISSOCK(st.st_mode));
    check("lseek -> ESPIPE", lseek(fd, 0, SEEK_SET) == -1 && errno == ESPIPE);
    check("getsockopt SO_TYPE = SOCK_DGRAM",
          getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) == 0 && type == SOCK_DGRAM);
    check("sendto on a tty -> ENOTSOCK", sendto(1, "x", 1, 0, 0, 0) == -1 && errno == ENOTSOCK);

    int ttl = 0;
    check("IP_TTL 0 -> EINVAL", setsockopt(fd, IPPROTO_IP, IP_TTL, &ttl, sizeof(ttl)) == -1 &&
                                errno == EINVAL);
    ttl = 5;
    setsockopt(fd, IPPROTO_IP, IP_TTL, &ttl, sizeof(ttl));
    ttl = 0;
    len = sizeof(ttl);
    check("IP_TTL 5 set and read back",
          getsockopt(fd, IPPROTO_IP, IP_TTL, &ttl, &len) == 0 && ttl == 5);

    close(fd);
}

static void test_bind(void)
{
    int a = bound_socket("127.0.0.1", 5000);
    check("bind 127.0.0.1:5000", a >= 0);

    int b = bound_socket("0.0.0.0", 5000);
    check("bind the same port again -> EADDRINUSE", b < 0 && errno == EADDRINUSE);

    b = bound_socket("10.9.9.9", 5001);
    check("bind to an address we do not have -> EADDRNOTAVAIL",
          b < 0 && errno == EADDRNOTAVAIL);

    struct sockaddr_in name;
    socklen_t len = sizeof(name);
    check("getsockname -> 127.0.0.1:5000",
          getsockname(a, SA(name), &len) == 0 && len == sizeof(name) &&
          ntohs(name.sin_port) == 5000 && name.sin_addr.s_addr == htonl(INADDR_LOOPBACK));

    close(a);
    a = bound_socket("127.0.0.1", 5000);
    check("port free again after close", a >= 0);
    close(a);
}

static void test_datagrams(void)
{
    int a = bound_socket("127.0.0.1", 5000);
    int b = udp_socket();
    struct sockaddr_in to = addr_of("127.0.0.1", 5000);
    char buf[64];

    check("sendto from an unbound socket",
          sendto(b, "hello", 5, 0, SA(to), sizeof(to)) == 5);

    int port = local_port(b);
    check("... which got an ephemeral port (49152~)", port >= 49152 && port <= 65535);

    struct sockaddr_in from;
    socklen_t len = sizeof(from);
    set_timeout_ms(a, 1000);
    int n = recvfrom(a, buf, sizeof(buf), 0, SA(from), &len);

    check("recvfrom gets it, sender 127.0.0.1:<ephemeral>",
          n == 5 && memcmp(buf, "hello", 5) == 0 &&
          from.sin_addr.s_addr == htonl(INADDR_LOOPBACK) && ntohs(from.sin_port) == port);

    /* Two datagrams: peek, then a short read that discards the rest of the first. */
    sendto(b, "first datagram", 14, 0, SA(to), sizeof(to));
    sendto(b, "second", 6, 0, SA(to), sizeof(to));

    n = recv(a, buf, sizeof(buf), MSG_PEEK);
    int n2 = recv(a, buf, 5, 0);
    check("MSG_PEEK leaves it, short read truncates", n == 14 && n2 == 5 &&
          memcmp(buf, "first", 5) == 0);

    n = recv(a, buf, sizeof(buf), 0);
    check("... and the next read is the next datagram", n == 6 && memcmp(buf, "second", 6) == 0);

    check("MSG_DONTWAIT on an empty socket -> EAGAIN",
          recv(a, buf, sizeof(buf), MSG_DONTWAIT) == -1 && errno == EAGAIN);

    set_timeout_ms(a, 200);
    unsigned int t0 = uptime_ms();
    n = recv(a, buf, sizeof(buf), 0);
    unsigned int waited = uptime_ms() - t0;
    check("SO_RCVTIMEO 200 ms -> EAGAIN after ~200 ms",
          n == -1 && errno == EAGAIN && waited >= 190 && waited <= 400);

    /* 65507 bytes: UDP header and data in the largest IP datagram; past that, EMSGSIZE. */
    char *big = malloc(65508), *back = malloc(65508);

    for (int i = 0; i < 65508; i++)
        big[i] = (char)(i * 7 + i / 251);

    check("65508-byte datagram -> EMSGSIZE",
          sendto(b, big, 65508, 0, SA(to), sizeof(to)) == -1 && errno == EMSGSIZE);

    check("write on an unconnected socket -> EDESTADDRREQ",
          write(b, "x", 1) == -1 && errno == EDESTADDRREQ);

    struct sockaddr_in bcast = addr_of("255.255.255.255", 5000);
    check("broadcast without SO_BROADCAST -> EACCES",
          sendto(b, "x", 1, 0, SA(bcast), sizeof(bcast)) == -1 && errno == EACCES);

    /* 1472 bytes: the most that fits in one 1500-byte IP datagram. */
    n = sendto(b, big, 1472, 0, SA(to), sizeof(to));
    set_timeout_ms(a, 1000);
    n2 = recv(a, back, 65508, 0);
    check("1472-byte datagram arrives whole", n == 1472 && n2 == 1472);

    /* Larger ones go out in IP fragments (loopback MTU 1500) and are put back together. */
    n = sendto(b, big, 3000, 0, SA(to), sizeof(to));
    n2 = recv(a, back, 65508, 0);
    check("3000-byte datagram: 3 fragments, arrives whole",
          n == 3000 && n2 == 3000 && memcmp(big, back, 3000) == 0);

    n = sendto(b, big, 65507, 0, SA(to), sizeof(to));
    n2 = recv(a, back, 65508, 0);
    check("65507-byte datagram: 45 fragments, arrives whole",
          n == 65507 && n2 == 65507 && memcmp(big, back, 65507) == 0);

    free(big);
    free(back);

    close(a);
    close(b);
}

static void test_connected(void)
{
    int a = bound_socket("127.0.0.1", 5000);
    int b = udp_socket();
    int c = udp_socket();
    struct sockaddr_in to = addr_of("127.0.0.1", 5000);
    char buf[64];

    check("connect", connect(b, SA(to), sizeof(to)) == 0);

    struct sockaddr_in peer;
    socklen_t len = sizeof(peer);
    check("getpeername -> 127.0.0.1:5000",
          getpeername(b, SA(peer), &len) == 0 && ntohs(peer.sin_port) == 5000);

    check("write() on a connected socket", write(b, "via write", 9) == 9);

    struct sockaddr_in from;
    len = sizeof(from);
    set_timeout_ms(a, 1000);
    int n = recvfrom(a, buf, sizeof(buf), 0, SA(from), &len);
    check("... arrives", n == 9 && memcmp(buf, "via write", 9) == 0);

    /* Answer through sendto, read through read(). */
    sendto(a, "reply", 5, 0, SA(from), len);
    set_timeout_ms(b, 1000);
    n = read(b, buf, sizeof(buf));
    check("read() gets the reply", n == 5 && memcmp(buf, "reply", 5) == 0);

    /* Someone else writing to b's port: a connected socket ignores it. */
    struct sockaddr_in b_addr = addr_of("127.0.0.1", local_port(b));
    sendto(c, "stranger", 8, 0, SA(b_addr), sizeof(b_addr));
    msleep(50);
    check("connected socket ignores other senders",
          recv(b, buf, sizeof(buf), MSG_DONTWAIT) == -1 && errno == EAGAIN);

    close(a);
    close(b);
    close(c);

    /* Nobody on the port: the ICMP port unreachable becomes ECONNREFUSED. */
    int d = udp_socket();
    struct sockaddr_in nobody = addr_of("127.0.0.1", 5999);

    connect(d, SA(nobody), sizeof(nobody));
    send(d, "anyone?", 7, 0);
    set_timeout_ms(d, 1000);
    n = recv(d, buf, sizeof(buf), 0);
    check("closed port -> ECONNREFUSED on the next recv", n == -1 && errno == ECONNREFUSED);

    int err = -1;
    len = sizeof(err);
    check("... reported once (SO_ERROR is 0 after)",
          getsockopt(d, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0);
    close(d);
}

static void test_fork(void)
{
    int a = bound_socket("127.0.0.1", 5000);
    struct sockaddr_in to = addr_of("127.0.0.1", 5000);

    fflush(stdout);

    int pid = fork();

    if (pid == 0)
    {
        /* The child shares the socket: wait for a question, answer it. */
        char buf[32];
        struct sockaddr_in from;
        socklen_t len = sizeof(from);

        set_timeout_ms(a, 2000);
        int n = recvfrom(a, buf, sizeof(buf), 0, SA(from), &len);

        if (n > 0)
            sendto(a, "pong", 4, 0, SA(from), len);

        exit(n == 4 ? 0 : 1);
    }

    int b = udp_socket();
    char buf[32];

    sendto(b, "ping", 4, 0, SA(to), sizeof(to));
    set_timeout_ms(b, 2000);
    int n = recv(b, buf, sizeof(buf), 0);

    int status = -1;
    waitpid(pid, &status, 0);

    check("fork: the child answers on the shared socket",
          n == 4 && memcmp(buf, "pong", 4) == 0 && status == 0);

    /* The child's exit closed its descriptor only. */
    sendto(b, "still", 5, 0, SA(to), sizeof(to));
    set_timeout_ms(a, 1000);
    check("... and the parent's copy still works", recv(a, buf, sizeof(buf), 0) == 5);

    close(a);
    close(b);
}

static void test_queue_limit(void)
{
    int a = bound_socket("127.0.0.1", 5000);
    int b = udp_socket();
    struct sockaddr_in to = addr_of("127.0.0.1", 5000);
    char buf[1000];
    int got = 0;

    memset(buf, 'q', sizeof(buf));

    for (int i = 0; i < 100; i++)
    {
        sendto(b, buf, sizeof(buf), 0, SA(to), sizeof(to));

        if (i % 20 == 19)
            msleep(20);         /* let netd keep up; only the socket's queue should fill */
    }

    msleep(100);

    while (recv(a, buf, sizeof(buf), MSG_DONTWAIT) == (int)sizeof(buf))
        got++;

    printf("  (100 x 1000 bytes sent unread: %d queued)\n", got);
    check("receive queue stops at 64 KB, the rest dropped", got >= 60 && got <= 66);

    close(a);
    close(b);
}

static void test_raw_icmp(void)
{
    int fd = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    struct sockaddr_in to = addr_of("127.0.0.1", 0);
    uint8_t m[16] = { 8, 0, 0, 0, 0x12, 0x34, 0, 1, 'r', 'a', 'w', '!', 0, 0, 0, 0 };
    uint32_t sum = 0;

    for (int i = 0; i < 16; i += 2)
        sum += (uint32_t)((m[i] << 8) | m[i + 1]);

    while (sum >> 16)
        sum = (sum & 0xFFFF) + (sum >> 16);

    m[2] = (uint8_t)(~sum >> 8);
    m[3] = (uint8_t)~sum;

    check("raw ICMP socket", fd >= 0);
    check("send an echo request to 127.0.0.1",
          sendto(fd, m, sizeof(m), 0, SA(to), sizeof(to)) == sizeof(m));

    /* We see our own request too (loopback); look for the reply. */
    uint8_t buf[128];
    int found = 0;

    set_timeout_ms(fd, 1000);

    for (int i = 0; i < 4 && !found; i++)
    {
        int n = recv(fd, buf, sizeof(buf), 0);

        if (n < 0)
            break;

        int hlen = (buf[0] & 0x0F) * 4;

        found = n == hlen + 16 && buf[hlen] == 0 && buf[hlen + 4] == 0x12 &&
                buf[hlen + 5] == 0x34 && memcmp(buf + hlen + 8, "raw!", 4) == 0 &&
                buf[8] == 64;
    }

    check("... echo reply read with its IP header (TTL 64)", found);
    close(fd);
}

/* A DNS question for example.com to QEMU's resolver at 10.0.2.3: real traffic over eth0. */
static void test_dns(void)
{
    struct netinfo n;
    int have_eth0 = 0;

    for (int i = 0; netinfo(i, &n) == 0; i++)
        if (strcmp(n.name, "eth0") == 0 && (n.flags & NETIF_UP))
            have_eth0 = 1;

    if (!have_eth0)
    {
        printf("%-52s skip\n", "DNS query to 10.0.2.3 (no eth0)");
        return;
    }

    static const uint8_t query[] =
    {
        0xBE, 0xEF, 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, 0,     /* id, recursion desired, 1 question */
        7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0,
        0, 1, 0, 1,                                          /* type A, class IN */
    };

    int fd = udp_socket();
    struct sockaddr_in dns = addr_of("10.0.2.3", 53);
    uint8_t buf[512];

    sendto(fd, query, sizeof(query), 0, SA(dns), sizeof(dns));
    set_timeout_ms(fd, 3000);

    struct sockaddr_in from;
    socklen_t len = sizeof(from);
    int r = recvfrom(fd, buf, sizeof(buf), 0, SA(from), &len);
    int answers = r >= 12 ? (buf[6] << 8) | buf[7] : 0;

    /* The first A record: skip the question, then look for type 1 data of length 4. */
    for (int i = (int)sizeof(query); answers && i + 14 <= r; i++)
    {
        if (buf[i] == 0 && buf[i + 1] == 1 && buf[i + 8] == 0 && buf[i + 9] == 4)
        {
            printf("  (example.com is %u.%u.%u.%u)\n", buf[i + 10], buf[i + 11], buf[i + 12],
                   buf[i + 13]);
            break;
        }
    }

    check("DNS query to 10.0.2.3 answered (same id, from :53)",
          r > 12 && buf[0] == 0xBE && buf[1] == 0xEF && (buf[2] & 0x80) &&
          ntohs(from.sin_port) == 53 && from.sin_addr.s_addr == dns.sin_addr.s_addr);

    close(fd);
}

/* udptest echo <port> [n] */
static int echo_server(int port, int count)
{
    int fd = bound_socket("0.0.0.0", port);

    if (fd < 0)
    {
        perror("udptest: bind");
        return 1;
    }

    printf("echoing %d datagram(s) on UDP port %d\n", count, port);
    fflush(stdout);

    for (int i = 0; i < count; i++)
    {
        char buf[1500];
        struct sockaddr_in from;
        socklen_t len = sizeof(from);
        int n = recvfrom(fd, buf, sizeof(buf), 0, SA(from), &len);

        if (n < 0)
        {
            perror("udptest: recvfrom");
            return 1;
        }

        printf("  %d bytes from %s:%d\n", n, inet_ntoa(from.sin_addr), ntohs(from.sin_port));
        sendto(fd, buf, n, 0, SA(from), len);
    }

    close(fd);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 2 && strcmp(argv[1], "echo") == 0)
        return echo_server(atoi(argv[2]), argc > 3 ? atoi(argv[3]) : 1);

    test_create();
    test_bind();
    test_datagrams();
    test_connected();
    test_fork();
    test_queue_limit();
    test_raw_icmp();
    test_dns();

    printf("%d failure(s)\n", failures);
    return failures;
}
