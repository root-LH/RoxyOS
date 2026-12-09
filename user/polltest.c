#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>

/*
 * polltest: poll/select, O_NONBLOCK and fcntl on pipes and sockets,
 * non-blocking connect/accept, close-on-exec.
 * polltest fdcheck <fd>: exit 0 if fd is open (used by the close-on-exec test).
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

static short revents_of(int fd, short events, int timeout)
{
    struct pollfd p = { fd, events, 0 };
    int r = poll(&p, 1, timeout);

    return r < 0 ? -1 : p.revents;
}

static void test_pipes(void)
{
    int fds[2];
    char buf[64];

    pipe(fds);

    check("empty pipe: read end not ready, write end POLLOUT",
          revents_of(fds[0], POLLIN, 0) == 0 && revents_of(fds[1], POLLOUT, 0) == POLLOUT);

    unsigned int t0 = uptime_ms();
    short r = revents_of(fds[0], POLLIN, 150);
    unsigned int waited = uptime_ms() - t0;

    check("poll timeout 150 ms on an empty pipe -> 0 after ~150 ms",
          r == 0 && waited >= 140 && waited <= 400);

    write(fds[1], "abc", 3);
    check("after a write: POLLIN", revents_of(fds[0], POLLIN, 0) == POLLIN);

    /* A child writes later: poll wakes up for it. */
    int pid = fork();

    if (pid == 0)
    {
        msleep(100);
        write(fds[1], "def", 3);
        exit(0);
    }

    read(fds[0], buf, 3);
    t0 = uptime_ms();
    r = revents_of(fds[0], POLLIN, 2000);
    waited = uptime_ms() - t0;
    check("poll wakes when another process writes", r == POLLIN && waited >= 80 && waited < 1000);
    waitpid(pid, 0, 0);
    read(fds[0], buf, 3);

    check("fcntl F_GETFL: O_RDONLY, not O_NONBLOCK",
          (fcntl(fds[0], F_GETFL) & O_NONBLOCK) == 0);
    check("fcntl F_SETFL O_NONBLOCK", fcntl(fds[0], F_SETFL, O_NONBLOCK) == 0 &&
          (fcntl(fds[0], F_GETFL) & O_NONBLOCK) != 0);
    check("non-blocking read of an empty pipe -> EAGAIN",
          read(fds[0], buf, sizeof(buf)) == -1 && errno == EAGAIN);

    /* Fill the write end without blocking. */
    fcntl(fds[1], F_SETFL, O_NONBLOCK);

    int total = 0, n;
    static char block[512];

    while ((n = (int)write(fds[1], block, sizeof(block))) > 0)
        total += n;

    check("non-blocking write to a full pipe -> EAGAIN", n == -1 && errno == EAGAIN && total > 0);
    check("full pipe: no POLLOUT", revents_of(fds[1], POLLOUT, 0) == 0);

    read(fds[0], block, sizeof(block));
    check("after a read: POLLOUT again", revents_of(fds[1], POLLOUT, 0) == POLLOUT);

    while (read(fds[0], block, sizeof(block)) > 0)
        ;

    close(fds[1]);
    check("writer closed: POLLHUP on the read end",
          (revents_of(fds[0], POLLIN, 0) & POLLHUP) != 0);
    check("... and read returns 0", read(fds[0], buf, sizeof(buf)) == 0);
    close(fds[0]);

    pipe(fds);
    close(fds[0]);
    check("reader closed: POLLERR on the write end",
          (revents_of(fds[1], POLLOUT, 0) & POLLERR) != 0);
    close(fds[1]);

    struct pollfd bad[2] = { { 13, POLLIN, 0 }, { -1, POLLIN, 0 } };

    check("closed fd -> POLLNVAL, negative fd ignored",
          poll(bad, 2, 0) == 1 && bad[0].revents == POLLNVAL && bad[1].revents == 0);
    check("poll with too many fds -> EINVAL",
          poll(bad, POLL_MAX_FDS + 1, 0) == -1 && errno == EINVAL);
}

static void test_udp(void)
{
    int a = socket(AF_INET, SOCK_DGRAM, 0);
    int b = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    struct sockaddr_in to = addr_of("127.0.0.1", 7300);
    char buf[64];

    bind(a, SA(to), sizeof(to));

    check("UDP: POLLOUT at once, no POLLIN", revents_of(a, POLLIN | POLLOUT, 0) == POLLOUT);
    check("SOCK_NONBLOCK: recv -> EAGAIN", recv(b, buf, sizeof(buf), 0) == -1 && errno == EAGAIN);
    check("SOCK_NONBLOCK shows in F_GETFL", (fcntl(b, F_GETFL) & O_NONBLOCK) != 0);

    sendto(b, "ping", 4, 0, SA(to), sizeof(to));
    check("UDP: a datagram -> POLLIN", revents_of(a, POLLIN, 1000) == POLLIN);
    recv(a, buf, sizeof(buf), 0);

    /* select over two sockets, one ready. */
    fd_set rd;

    FD_ZERO(&rd);
    FD_SET(a, &rd);
    FD_SET(b, &rd);
    sendto(b, "x", 1, 0, SA(to), sizeof(to));

    struct timeval tv = { 1, 0 };
    int r = select((a > b ? a : b) + 1, &rd, 0, 0, &tv);

    check("select: 1 ready, the right one", r == 1 && FD_ISSET(a, &rd) && !FD_ISSET(b, &rd));
    recv(a, buf, sizeof(buf), 0);

    FD_ZERO(&rd);
    FD_SET(a, &rd);
    tv.tv_sec = 0;
    tv.tv_usec = 100000;

    unsigned int t0 = uptime_ms();
    r = select(a + 1, &rd, 0, 0, &tv);
    check("select timeout 100 ms -> 0", r == 0 && !FD_ISSET(a, &rd) && uptime_ms() - t0 >= 90);

    close(a);
    close(b);
}

static void test_tcp(void)
{
    int l = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    struct sockaddr_in at = addr_of("127.0.0.1", 7301);

    bind(l, SA(at), sizeof(at));
    listen(l, 4);

    check("non-blocking accept, nobody waiting -> EAGAIN",
          accept(l, 0, 0) == -1 && errno == EAGAIN);
    check("listener: no POLLIN yet", revents_of(l, POLLIN, 0) == 0);

    int c = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    int r = connect(c, SA(at), sizeof(at));

    check("non-blocking connect -> EINPROGRESS (or done)", r == 0 || errno == EINPROGRESS);

    struct pollfd p[2] = { { c, POLLOUT, 0 }, { l, POLLIN, 0 } };

    poll(p, 2, 2000);
    if (!(p[1].revents & POLLIN))
        poll(&p[1], 1, 2000);

    int err = -1;
    socklen_t len = sizeof(err);

    getsockopt(c, SOL_SOCKET, SO_ERROR, &err, &len);
    check("connect completes: POLLOUT, SO_ERROR 0", (p[0].revents & POLLOUT) && err == 0);
    check("listener: POLLIN when a connection waits", (p[1].revents & POLLIN) != 0);

    int s = accept(l, 0, 0);
    char buf[64];

    check("accept then succeeds", s >= 0);
    check("connected, nothing sent: POLLOUT only", revents_of(s, POLLIN | POLLOUT, 0) == POLLOUT);
    check("non-blocking recv on it -> EAGAIN",
          recv(s, buf, sizeof(buf), MSG_DONTWAIT) == -1 && errno == EAGAIN);

    send(c, "hello", 5, 0);
    check("data -> POLLIN", (revents_of(s, POLLIN, 1000) & POLLIN) != 0);
    check("... recv gets it", recv(s, buf, sizeof(buf), 0) == 5);

    shutdown(c, SHUT_WR);
    r = revents_of(s, POLLIN, 1000);
    check("peer's FIN -> POLLIN, read returns 0", (r & POLLIN) && recv(s, buf, sizeof(buf), 0) == 0);

    close(s);
    r = revents_of(c, POLLIN, 1000);
    check("both sides closed -> POLLHUP", (r & POLLHUP) != 0);
    close(c);

    /* Nobody on the port: the connect fails, poll says so, SO_ERROR says why. */
    c = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    at = addr_of("127.0.0.1", 7399);
    r = connect(c, SA(at), sizeof(at));

    short ev = r == 0 ? 0 : revents_of(c, POLLOUT, 2000);

    err = 0;
    len = sizeof(err);
    getsockopt(c, SOL_SOCKET, SO_ERROR, &err, &len);
    check("refused connect: POLLOUT|POLLERR, SO_ERROR ECONNREFUSED",
          r == -1 && (ev & POLLERR) && err == ECONNREFUSED);
    close(c);
    close(l);
}

static void test_cloexec(void)
{
    int fds[2];

    pipe(fds);

    check("F_GETFD: FD_CLOEXEC not set", fcntl(fds[0], F_GETFD) == 0);
    check("F_SETFD FD_CLOEXEC", fcntl(fds[0], F_SETFD, FD_CLOEXEC) == 0 &&
          fcntl(fds[0], F_GETFD) == FD_CLOEXEC);

    int d = fcntl(fds[0], F_DUPFD, 10);

    check("F_DUPFD 10: lowest free >= 10, without FD_CLOEXEC",
          d >= 10 && fcntl(d, F_GETFD) == 0);

    char arg[8], arg2[8];

    snprintf(arg, sizeof(arg), "%d", fds[0]);
    snprintf(arg2, sizeof(arg2), "%d", d);

    int pid = fork();

    if (pid == 0)
    {
        char *argv[] = { "polltest", "fdcheck", arg, 0 };
        execv("/bin/polltest", argv);
        _exit(99);
    }

    int st = -1;

    waitpid(pid, &st, 0);
    check("exec closes the FD_CLOEXEC descriptor", WIFEXITED(st) && WEXITSTATUS(st) == 1);

    pid = fork();

    if (pid == 0)
    {
        char *argv[] = { "polltest", "fdcheck", arg2, 0 };
        execv("/bin/polltest", argv);
        _exit(99);
    }

    waitpid(pid, &st, 0);
    check("... and keeps the other one", st == 0);

    close(d);
    close(fds[0]);
    close(fds[1]);
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "fdcheck") == 0)
        return fcntl(atoi(argv[2]), F_GETFD) < 0 ? 1 : 0;

    test_pipes();
    test_udp();
    test_tcp();
    test_cloexec();

    printf("%s: %d failure(s)\n", failures ? "FAILED" : "PASSED", failures);
    return failures ? 1 : 0;
}
