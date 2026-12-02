#ifndef _ARPA_INET_H
#define _ARPA_INET_H

#include <netinet/in.h>

/* "10.0.2.15" -> address (network order). Returns 1, or 0 if it is not a dotted quad. */
int inet_aton(const char *s, struct in_addr *out);

/* Same; INADDR_NONE (255.255.255.255) on error. */
#define INADDR_NONE 0xFFFFFFFFu
in_addr_t inet_addr(const char *s);

/* Address -> "a.b.c.d" in a static buffer. */
char *inet_ntoa(struct in_addr in);

/* AF_INET only. pton: 1 ok, 0 bad text, -1 bad family. ntop: dst, or 0 (errno set). */
int inet_pton(int af, const char *src, void *dst);
const char *inet_ntop(int af, const void *src, char *dst, socklen_t size);

#endif
