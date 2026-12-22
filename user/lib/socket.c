#include <sys/socket.h>

ssize_t send(int fd, const void *buf, size_t len, int flags)
{
    return sendto(fd, buf, len, flags, 0, 0);
}

ssize_t recv(int fd, void *buf, size_t len, int flags)
{
    return recvfrom(fd, buf, len, flags, 0, 0);
}

/*
 * i386: the socket calls all go through socketcall(op, args) with the
 * arguments in an array of 32-bit words, as on Linux. On x86-64 each is a
 * system call of its own (syscall.S).
 */
#ifndef __x86_64__

int socketcall(int op, unsigned int *args);     /* syscall.S */

#define ARG(x) ((unsigned int)(x))

int socket(int domain, int type, int protocol)
{
    unsigned int a[3] = { ARG(domain), ARG(type), ARG(protocol) };
    return socketcall(SOCKOP_SOCKET, a);
}

int bind(int fd, const struct sockaddr *addr, socklen_t len)
{
    unsigned int a[3] = { ARG(fd), ARG(addr), ARG(len) };
    return socketcall(SOCKOP_BIND, a);
}

int connect(int fd, const struct sockaddr *addr, socklen_t len)
{
    unsigned int a[3] = { ARG(fd), ARG(addr), ARG(len) };
    return socketcall(SOCKOP_CONNECT, a);
}

ssize_t sendto(int fd, const void *buf, size_t len, int flags,
               const struct sockaddr *to, socklen_t tolen)
{
    unsigned int a[6] = { ARG(fd), ARG(buf), ARG(len), ARG(flags), ARG(to), ARG(tolen) };
    return socketcall(SOCKOP_SENDTO, a);
}

ssize_t recvfrom(int fd, void *buf, size_t len, int flags,
                 struct sockaddr *from, socklen_t *fromlen)
{
    unsigned int a[6] = { ARG(fd), ARG(buf), ARG(len), ARG(flags), ARG(from), ARG(fromlen) };
    return socketcall(SOCKOP_RECVFROM, a);
}

int listen(int fd, int backlog)
{
    unsigned int a[2] = { ARG(fd), ARG(backlog) };
    return socketcall(SOCKOP_LISTEN, a);
}

int accept(int fd, struct sockaddr *addr, socklen_t *len)
{
    unsigned int a[3] = { ARG(fd), ARG(addr), ARG(len) };
    return socketcall(SOCKOP_ACCEPT, a);
}

int shutdown(int fd, int how)
{
    unsigned int a[2] = { ARG(fd), ARG(how) };
    return socketcall(SOCKOP_SHUTDOWN, a);
}

int getsockname(int fd, struct sockaddr *addr, socklen_t *len)
{
    unsigned int a[3] = { ARG(fd), ARG(addr), ARG(len) };
    return socketcall(SOCKOP_GETSOCKNAME, a);
}

int getpeername(int fd, struct sockaddr *addr, socklen_t *len)
{
    unsigned int a[3] = { ARG(fd), ARG(addr), ARG(len) };
    return socketcall(SOCKOP_GETPEERNAME, a);
}

int setsockopt(int fd, int level, int name, const void *value, socklen_t len)
{
    unsigned int a[5] = { ARG(fd), ARG(level), ARG(name), ARG(value), ARG(len) };
    return socketcall(SOCKOP_SETSOCKOPT, a);
}

int getsockopt(int fd, int level, int name, void *value, socklen_t *len)
{
    unsigned int a[5] = { ARG(fd), ARG(level), ARG(name), ARG(value), ARG(len) };
    return socketcall(SOCKOP_GETSOCKOPT, a);
}

#endif
