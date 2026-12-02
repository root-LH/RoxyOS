#ifndef _NETINET_IN_H
#define _NETINET_IN_H

#include <stdint.h>
#include <sys/socket.h>     /* struct sockaddr_in, struct in_addr, IPPROTO_*, INADDR_* (abi.h) */

typedef uint16_t in_port_t;
typedef uint32_t in_addr_t;

/* Network byte order is big-endian; x86 is little-endian. */
static inline uint16_t htons(uint16_t x)
{
    return (uint16_t)((x << 8) | (x >> 8));
}

static inline uint32_t htonl(uint32_t x)
{
    return (x << 24) | ((x & 0xFF00u) << 8) | ((x >> 8) & 0xFF00u) | (x >> 24);
}

static inline uint16_t ntohs(uint16_t x)
{
    return htons(x);
}

static inline uint32_t ntohl(uint32_t x)
{
    return htonl(x);
}

#define INET_ADDRSTRLEN 16

#endif
