#ifndef _SYS_SOCKET_H
#define _SYS_SOCKET_H

#include <stddef.h>
#include "abi.h"    /* AF_INET, SOCK_*, SOL_SOCKET, SO_*, MSG_*, struct sockaddr */

/*
 * BSD sockets, IPv4: SOCK_STREAM (TCP), SOCK_DGRAM (UDP) and SOCK_RAW with IPPROTO_ICMP.
 * A socket is a file descriptor: read/write/close/dup work on it.
 * All calls return -1 and set errno on failure.
 */

#ifndef _SSIZE_T_DEFINED
#define _SSIZE_T_DEFINED
typedef __PTRDIFF_TYPE__ ssize_t;
#endif

typedef unsigned int socklen_t;
typedef unsigned short sa_family_t;

int socket(int domain, int type, int protocol);
int bind(int fd, const struct sockaddr *addr, socklen_t len);

/*
 * TCP: waits until the connection is made (ECONNREFUSED, ETIMEDOUT after
 * ~31 s). With O_NONBLOCK it fails with EINPROGRESS at once: poll for
 * POLLOUT, then read the outcome with getsockopt(SO_ERROR).
 */
int connect(int fd, const struct sockaddr *addr, socklen_t len);

/* TCP server: listen (backlog up to 16), then accept each connection as a new descriptor. */
int listen(int fd, int backlog);
int accept(int fd, struct sockaddr *addr, socklen_t *len);

/* TCP: SHUT_WR sends FIN after what was written (the peer reads end of file), SHUT_RD, SHUT_RDWR. */
int shutdown(int fd, int how);

ssize_t sendto(int fd, const void *buf, size_t len, int flags,
               const struct sockaddr *to, socklen_t tolen);
ssize_t recvfrom(int fd, void *buf, size_t len, int flags,
                 struct sockaddr *from, socklen_t *fromlen);
ssize_t send(int fd, const void *buf, size_t len, int flags);
ssize_t recv(int fd, void *buf, size_t len, int flags);

int getsockname(int fd, struct sockaddr *addr, socklen_t *len);
int getpeername(int fd, struct sockaddr *addr, socklen_t *len);

int setsockopt(int fd, int level, int name, const void *value, socklen_t len);
int getsockopt(int fd, int level, int name, void *value, socklen_t *len);

#endif
