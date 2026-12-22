#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include "arch.h"

/*
 * L8: socketpair, sendmsg, recvmsg and a vfork that shares memory: what
 * musl's DNS lookups and busybox's https need. Runs on Linux too (same results).
 */

static int failures;
static void *volatile bad = (void *)8;     /* no address of ours */

static void check(const char *what, int ok)
{
    printf("%-52s %s\n", what, ok ? "ok" : "FAIL");
    fflush(stdout);
    failures += !ok;
}

static int events(int fd, int want)
{
    struct pollfd p = { .fd = fd, .events = (short)want };

    return poll(&p, 1, 0) < 0 ? -1 : p.revents;
}

#define BIG 300000

static void pairs(void)
{
    int sv[2], v = 0;
    char buf[64];
    struct stat st;
    socklen_t len = sizeof(v);

    signal(SIGPIPE, SIG_IGN);

    check("socketpair", socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    check("nothing yet: only POLLOUT", events(sv[0], POLLIN | POLLOUT) == POLLOUT);
    check("both directions",
          write(sv[0], "ping", 4) == 4 && write(sv[1], "pong!", 5) == 5 &&
          read(sv[1], buf, sizeof(buf)) == 4 && memcmp(buf, "ping", 4) == 0 &&
          read(sv[0], buf, sizeof(buf)) == 5 && memcmp(buf, "pong!", 5) == 0);
    check("fstat: a socket", fstat(sv[0], &st) == 0 && S_ISSOCK(st.st_mode));
    check("SO_TYPE", getsockopt(sv[0], SOL_SOCKET, SO_TYPE, &v, &len) == 0 && v == SOCK_STREAM);
    check("lseek -> ESPIPE", lseek(sv[0], 0, SEEK_CUR) == -1 && errno == ESPIPE);

    check("send, MSG_PEEK, recv",
          send(sv[0], "abc", 3, MSG_NOSIGNAL) == 3 &&
          recv(sv[1], buf, 2, MSG_PEEK) == 2 && recv(sv[1], buf, sizeof(buf), 0) == 3 && memcmp(buf, "abc", 3) == 0);
    check("empty, MSG_DONTWAIT -> EAGAIN",
          recv(sv[1], buf, sizeof(buf), MSG_DONTWAIT) == -1 && errno == EAGAIN);

    /* More than fits, both ways through one child that sends it back. */
    pid_t pid = fork();

    if (pid == 0)
    {
        static char copy[8192];
        ssize_t n;

        close(sv[0]);

        while ((n = read(sv[1], copy, sizeof(copy))) > 0)
        {
            if (write(sv[1], copy, (size_t)n) != n)
                _exit(1);
        }

        _exit(n == 0 ? 7 : 1);
    }

    close(sv[1]);

    int sent = 0, got = 0, wrong = 0, status = 0;

    fcntl(sv[0], F_SETFL, O_NONBLOCK);

    while (got < BIG)
    {
        struct pollfd p = { .fd = sv[0], .events = (short)(POLLIN | (sent < BIG ? POLLOUT : 0)) };
        static unsigned char block[5000];

        if (poll(&p, 1, 10000) <= 0)
            break;

        if ((p.revents & POLLOUT) && sent < BIG)
        {
            int part = BIG - sent < (int)sizeof(block) ? BIG - sent : (int)sizeof(block);

            for (int i = 0; i < part; i++)
                block[i] = (unsigned char)((sent + i) * 7 + (sent + i) / 256);

            ssize_t n = write(sv[0], block, (size_t)part);

            sent += n > 0 ? (int)n : 0;
        }

        if (p.revents & POLLIN)
        {
            ssize_t n = read(sv[0], block, sizeof(block));

            for (int i = 0; i < n; i++)
                wrong += block[i] != (unsigned char)((got + i) * 7 + (got + i) / 256);

            got += n > 0 ? (int)n : 0;
        }
    }

    check("300 KB there and back, non-blocking with poll", sent == BIG && got == BIG && !wrong);
    check("shutdown(SHUT_WR) ends the child's reads",
          shutdown(sv[0], SHUT_WR) == 0 && waitpid(pid, &status, 0) == pid && WEXITSTATUS(status) == 7);
    check("write after SHUT_WR -> EPIPE", write(sv[0], "x", 1) == -1 && errno == EPIPE);
    check("other end gone: POLLIN, POLLHUP, read 0",
          (events(sv[0], POLLIN) & (POLLIN | POLLHUP)) == (POLLIN | POLLHUP) && read(sv[0], buf, sizeof(buf)) == 0);
    close(sv[0]);

    check("socketpair SOCK_CLOEXEC | SOCK_NONBLOCK",
          socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, sv) == 0 &&
          fcntl(sv[1], F_GETFD) == FD_CLOEXEC && read(sv[1], buf, 1) == -1 && errno == EAGAIN);
    close(sv[1]);
    check("write to a closed end -> EPIPE", send(sv[0], "x", 1, MSG_NOSIGNAL) == -1 && errno == EPIPE);
    close(sv[0]);
    check("socketpair(AF_INET) fails", socketpair(AF_INET, SOCK_STREAM, 0, sv) == -1 && errno == EOPNOTSUPP);
    check("socketpair to a bad address -> EFAULT",
          socketpair(AF_UNIX, SOCK_STREAM, 0, bad) == -1 && errno == EFAULT);
}

static void messages(void)
{
    int sv[2];
    char a[4] = "", b[16] = "";
    struct iovec out[3] = { { "he", 2 }, { "", 0 }, { "llo world", 9 } };
    struct iovec in[2] = { { a, 3 }, { b, sizeof(b) } };
    struct msghdr mh = { .msg_iov = out, .msg_iovlen = 3 };

    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    check("sendmsg gathers", sendmsg(sv[0], &mh, 0) == 11);

    mh = (struct msghdr){ .msg_iov = in, .msg_iovlen = 2, .msg_flags = -1 };
    check("recvmsg scatters, sets msg_flags",
          recvmsg(sv[1], &mh, 0) == 11 && memcmp(a, "hel", 3) == 0 && memcmp(b, "lo world", 8) == 0 && mh.msg_flags == 0);

    write(sv[0], "keep", 4);
    in[1].iov_base = (void *)8;
    in[0].iov_len = 1;
    check("recvmsg into a bad buffer -> EFAULT", recvmsg(sv[1], &mh, 0) == -1 && errno == EFAULT);
    mh.msg_iovlen = 100000;
    check("too many buffers -> EMSGSIZE", recvmsg(sv[1], &mh, 0) == -1 && errno == EMSGSIZE);
    check("bad msghdr -> EFAULT", syscall(SYS_recvmsg, sv[1], bad, 0) == -1 && errno == EFAULT);
    check("not a socket -> ENOTSOCK", recvmsg(0, &mh, 0) == -1 && errno == ENOTSOCK);
    close(sv[0]);
    close(sv[1]);

    /* UDP over loopback: the sender's address, and a datagram cut short. */
    int rx = socket(AF_INET, SOCK_DGRAM, 0), tx = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    struct sockaddr_in me = to, from;
    socklen_t len = sizeof(to);

    struct timeval limit = { 5, 0 };        /* fail rather than hang if a datagram is lost */

    setsockopt(rx, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
    bind(rx, (struct sockaddr *)&to, sizeof(to));
    getsockname(rx, (struct sockaddr *)&to, &len);
    bind(tx, (struct sockaddr *)&me, sizeof(me));
    len = sizeof(me);
    getsockname(tx, (struct sockaddr *)&me, &len);

    mh = (struct msghdr){ .msg_name = &to, .msg_namelen = sizeof(to), .msg_iov = out, .msg_iovlen = 3 };
    check("sendmsg to an address, twice", sendmsg(tx, &mh, 0) == 11 && sendmsg(tx, &mh, 0) == 11);

    in[0] = (struct iovec){ a, 3 };
    in[1] = (struct iovec){ b, 8 };
    memset(&from, 0, sizeof(from));
    mh = (struct msghdr){ .msg_name = &from, .msg_namelen = sizeof(from), .msg_iov = in, .msg_iovlen = 2 };
    check("recvmsg: a datagram that just fits, and its sender",
          recvmsg(rx, &mh, 0) == 11 && !(mh.msg_flags & MSG_TRUNC) && mh.msg_namelen == sizeof(from) &&
          from.sin_port == me.sin_port && from.sin_addr.s_addr == htonl(INADDR_LOOPBACK));

    in[1].iov_len = 7;
    mh.msg_control = b;
    mh.msg_controllen = 4;
    check("one byte short: MSG_TRUNC",
          recvmsg(rx, &mh, 0) == 10 && (mh.msg_flags & MSG_TRUNC) && mh.msg_controllen == 0);
    check("nothing left -> EAGAIN", recvmsg(rx, &mh, MSG_DONTWAIT) == -1 && errno == EAGAIN);
    close(rx);
    close(tx);
}

extern char **environ;

/* A process that a signal ends while its vfork child still runs in its memory. */
static void killed_parent(void)
{
    int status = 0;
    pid_t pid = fork();

    if (pid == 0)
    {
        if (vfork() == 0)
        {
            usleep(300000);
            _exit(0);
        }

        for (;;)
            pause();
    }

    usleep(100000);
    kill(pid, SIGKILL);
    check("vfork: the waiting parent is killed",
          waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
}

static void vforks(void)
{
    static volatile int shared;
    static char *volatile block;
    int status = 0;
    pid_t pid, spawned = 0;
    char *no_args[] = { "x", 0 };
    char *true_args[] = { BUSYBOX, "true", 0 };

    pid = vfork();

    if (pid == 0)
    {
        usleep(50000);
        shared = 1;
        execv("/no/such/program", no_args);
        shared = errno;
        _exit(3);
    }

    check("vfork: parent waits, sees the child's writes", shared == ENOENT);
    check("vfork: exit status", waitpid(pid, &status, 0) == pid && WEXITSTATUS(status) == 3);

    pid = vfork();

    if (pid == 0)
    {
        /* The memory the child adds belongs to the parent after it (musl's sbrk always fails). */
        long old = syscall(SYS_brk, 0);

        if (syscall(SYS_brk, old + 40000) != old + 40000)
            _exit(1);

        block = (char *)old;
        memset(block, 'h', 40000);
        _exit(0);
    }

    waitpid(pid, &status, 0);
    check("vfork: the child's heap growth stays",
          block && block[39999] == 'h' && syscall(SYS_brk, 0) == (long)block + 40000 &&
          syscall(SYS_brk, (long)block + 50000) == (long)block + 50000);

    pid = vfork();

    if (pid == 0)
    {
        shared = 5;
        kill(getpid(), SIGTERM);
        _exit(0);
    }

    check("vfork: child ended by a signal",
          shared == 5 && waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);

    killed_parent();

    check("posix_spawn of nothing -> ENOENT",
          posix_spawn(&spawned, "/no/such/program", 0, 0, no_args, environ) == ENOENT);

    if (access(BUSYBOX, X_OK) == 0)
    {
        int ok = 1;

        /* Many times: every exec must leave our memory alone. */
        for (int i = 0; i < 20 && ok; i++)
        {
            ok = posix_spawn(&spawned, BUSYBOX, 0, 0, true_args, environ) == 0 &&
                 waitpid(spawned, &status, 0) == spawned && status == 0 && block[i * 1000] == 'h';
        }

        check("posix_spawn, 20 times", ok);
    }
}

int main(void)
{
    pairs();
    messages();
    vforks();
    printf("%d failure(s)\n", failures);
    return failures != 0;
}
