#ifndef _NETDB_H
#define _NETDB_H

#include <sys/socket.h>
#include <netinet/in.h>

/*
 * Name lookup, IPv4 only. A name is looked up in /etc/hosts first, then
 * asked of the DNS servers in /etc/resolv.conf ("nameserver a.b.c.d"
 * lines, written by the kernel DHCP client) over UDP port 53: A records
 * only, CNAMEs followed. Each server gets two tries of 2 seconds.
 */

/* ---- gethostbyname ---- */

struct hostent
{
    char *h_name;           /* canonical name */
    char **h_aliases;       /* other names (0-terminated) */
    int h_addrtype;         /* AF_INET */
    int h_length;           /* 4 */
    char **h_addr_list;     /* struct in_addr's, network order (0-terminated) */
};

#define h_addr h_addr_list[0]

/* Why gethostbyname failed. */
extern int h_errno;

#define HOST_NOT_FOUND 1    /* no such name (NXDOMAIN) */
#define TRY_AGAIN      2    /* no server answered, or one failed (SERVFAIL) */
#define NO_RECOVERY    3    /* the server refused, or its answer was unusable */
#define NO_DATA        4    /* the name exists but has no IPv4 address */
#define NO_ADDRESS     NO_DATA

/* The result lives in static storage, overwritten by the next call. 0 on failure (h_errno). */
struct hostent *gethostbyname(const char *name);

const char *hstrerror(int err);

/* "s: message" for h_errno on stderr. */
void herror(const char *s);

/* ---- getaddrinfo ---- */

struct addrinfo
{
    int ai_flags;
    int ai_family;          /* AF_INET */
    int ai_socktype;        /* SOCK_STREAM, SOCK_DGRAM, SOCK_RAW */
    int ai_protocol;
    socklen_t ai_addrlen;
    struct sockaddr *ai_addr;   /* a struct sockaddr_in */
    char *ai_canonname;     /* first entry only, with AI_CANONNAME */
    struct addrinfo *ai_next;
};

/* ai_flags */
#define AI_PASSIVE      0x0001  /* node 0: INADDR_ANY (for bind) instead of 127.0.0.1 */
#define AI_CANONNAME    0x0002
#define AI_NUMERICHOST  0x0004  /* node must be a dotted quad: no lookup */
#define AI_NUMERICSERV  0x0400  /* service must be a number */

/* getaddrinfo errors (as in glibc) */
#define EAI_BADFLAGS    -1
#define EAI_NONAME      -2
#define EAI_AGAIN       -3
#define EAI_FAIL        -4
#define EAI_NODATA      -5
#define EAI_FAMILY      -6
#define EAI_SOCKTYPE    -7
#define EAI_SERVICE     -8
#define EAI_MEMORY      -10
#define EAI_SYSTEM      -11     /* see errno */

/*
 * node: name or dotted quad (0: the local host). service: port number,
 * or a well-known name ("http", "domain", ...). Without a socket type in
 * hints there is one entry per address for SOCK_STREAM and SOCK_DGRAM.
 * Returns 0 with *res to free with freeaddrinfo, or an EAI_* error.
 */
int getaddrinfo(const char *node, const char *service, const struct addrinfo *hints,
                struct addrinfo **res);
void freeaddrinfo(struct addrinfo *res);
const char *gai_strerror(int err);

/* ---- RoxyOS: one DNS question, for host/nslookup ---- */

#define DNS_PORT        53
#define DNS_NAME_MAX    256     /* a name in text, with its NUL */
#define DNS_MAX_ADDRS   16
#define DNS_MAX_CHAIN   8       /* CNAMEs followed */
#define DNS_MAX_SERVERS 3

/* DNS response codes */
#define DNS_NOERROR     0
#define DNS_FORMERR     1
#define DNS_SERVFAIL    2
#define DNS_NXDOMAIN    3
#define DNS_NOTIMP      4
#define DNS_REFUSED     5

struct dns_answer
{
    struct in_addr server;          /* who answered */
    int rcode;                      /* DNS_* */
    int authoritative;              /* the AA bit */
    int nchain;                     /* chain[0] is the name asked; chain[nchain-1] the canonical one */
    char chain[DNS_MAX_CHAIN + 1][DNS_NAME_MAX];
    int naddrs;
    struct in_addr addrs[DNS_MAX_ADDRS];
    unsigned int ttl;               /* of the first address */
};

/*
 * Asks for name's A records: of server, or (server.s_addr == 0) of each
 * /etc/resolv.conf server in turn until one gives an answer that is not
 * SERVFAIL/REFUSED. Returns 0 with *ans filled in (check ans->rcode), or
 * -1 with errno: EINVAL (bad name), ENOENT (no servers), ETIMEDOUT (no
 * answer), EBADMSG (an answer we could not read), or a socket error.
 */
int dns_query(const char *name, struct in_addr server, struct dns_answer *ans);

/* The name servers in /etc/resolv.conf (at most max). Returns how many. */
int dns_servers(struct in_addr *out, int max);

/* "NXDOMAIN" etc. */
const char *dns_rcode_name(int rcode);

#endif
