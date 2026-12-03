#include <netdb.h>
#include <arpa/inet.h>
#include <sys/time.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * Stub resolver: /etc/hosts, then A queries over UDP to the servers in
 * /etc/resolv.conf (RFC 1035). No TCP fallback for truncated answers,
 * no search domains, no cache.
 */

#define HOSTS_FILE      "/etc/hosts"
#define RESOLV_FILE     "/etc/resolv.conf"

#define DNS_TIMEOUT_MS  2000    /* per try */
#define DNS_TRIES       2       /* rounds over the servers */
#define DNS_HLEN        12
#define DNS_PACKET_MAX  1472    /* a UDP datagram in one Ethernet frame */
#define DNS_MAX_RRS     64      /* answer records looked at */

#define DNS_FLAG_QR     0x8000  /* a response */
#define DNS_FLAG_AA     0x0400
#define DNS_FLAG_RD     0x0100  /* please recurse */

#define TYPE_A          1
#define TYPE_CNAME      5
#define CLASS_IN        1

#define MAX_ALIASES     8

int h_errno;

static unsigned int get16(const unsigned char *p)
{
    return ((unsigned int)p[0] << 8) | p[1];
}

static unsigned int get32(const unsigned char *p)
{
    return (get16(p) << 16) | get16(p + 2);
}

static void put16(unsigned char *p, unsigned int v)
{
    p[0] = (unsigned char)(v >> 8);
    p[1] = (unsigned char)v;
}

const char *dns_rcode_name(int rcode)
{
    switch (rcode)
    {
        case DNS_NOERROR:  return "NOERROR";
        case DNS_FORMERR:  return "FORMERR";
        case DNS_SERVFAIL: return "SERVFAIL";
        case DNS_NXDOMAIN: return "NXDOMAIN";
        case DNS_NOTIMP:   return "NOTIMP";
        case DNS_REFUSED:  return "REFUSED";
        default:           return "UNKNOWN";
    }
}

/* Copies name without a trailing dot ("example.com." is the same name). 0, or -1 if too long. */
static int copy_name(char *out, const char *name)
{
    size_t len = strlen(name);

    if (len > 1 && name[len - 1] == '.')
        len--;

    if (len >= DNS_NAME_MAX)
        return -1;

    memcpy(out, name, len);
    out[len] = '\0';
    return 0;
}

/* ---- /etc/resolv.conf ---- */

static int is_space(int c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/* Splits line into whitespace-separated words, stopping at '#' or ';'. Returns the count. */
static int split(char *line, char **words, int max)
{
    int n = 0;
    char *p = line;

    while (*p && n < max)
    {
        while (is_space(*p))
            p++;

        if (*p == '\0' || *p == '#' || *p == ';')
            break;

        words[n++] = p;

        while (*p && !is_space(*p) && *p != '#')
            p++;

        if (*p == '#')
        {
            *p = '\0';
            break;
        }

        if (*p)
            *p++ = '\0';
    }

    return n;
}

int dns_servers(struct in_addr *out, int max)
{
    FILE *f = fopen(RESOLV_FILE, "r");
    char line[256];
    int n = 0;

    if (!f)
        return 0;

    while (n < max && fgets(line, sizeof(line), f))
    {
        char *w[2];

        if (split(line, w, 2) == 2 && strcmp(w[0], "nameserver") == 0 && inet_aton(w[1], &out[n]))
            n++;
    }

    fclose(f);
    return n;
}

/* ---- Messages ---- */

/* Text name -> labels. Returns the encoded length, or -1 if the name is not valid. */
static int encode_name(const char *name, unsigned char *out, int size)
{
    size_t len = strlen(name);

    if (len > 1 && name[len - 1] == '.')
        len--;

    if (len == 0 || len > 253 || name[len - 1] == '.')
        return -1;

    const char *p = name, *end = name + len;
    int o = 0;

    while (p < end)
    {
        const char *dot = p;

        while (dot < end && *dot != '.')
            dot++;

        int l = (int)(dot - p);

        if (l == 0 || l > 63 || o + 1 + l + 1 > size)
            return -1;

        out[o++] = (unsigned char)l;
        memcpy(out + o, p, (size_t)l);
        o += l;
        p = dot < end ? dot + 1 : end;
    }

    out[o++] = 0;
    return o;
}

/*
 * Reads the (possibly compressed) name at off into out as text. Returns
 * the offset just past it where it starts, or -1 if it is malformed.
 */
static int read_name(const unsigned char *m, int len, int off, char *out)
{
    int o = 0, next = -1, jumps = 0;

    for (;;)
    {
        if (off >= len)
            return -1;

        int l = m[off];

        if ((l & 0xC0) == 0xC0)
        {
            if (off + 1 >= len || ++jumps > 32)
                return -1;

            if (next < 0)
                next = off + 2;

            off = ((l & 0x3F) << 8) | m[off + 1];
            continue;
        }

        if (l & 0xC0)
            return -1;

        off++;

        if (l == 0)
            break;

        if (off + l > len || o + l + 2 > DNS_NAME_MAX)
            return -1;

        if (o)
            out[o++] = '.';

        memcpy(out + o, m + off, (size_t)l);
        o += l;
        off += l;
    }

    out[o] = '\0';
    return next >= 0 ? next : off;
}

/* One resource record of the answer section. */
typedef struct
{
    int name;           /* offsets in the message */
    int type;
    int class;
    unsigned int ttl;
    int rdata;
    int rdlen;
} rr_t;

/* Reads a response to a question about qname. Returns 0, or -1 if it is malformed. */
static int parse_response(const unsigned char *m, int n, const char *qname, struct dns_answer *ans)
{
    static rr_t rrs[DNS_MAX_RRS];
    char owner[DNS_NAME_MAX];
    unsigned int flags = get16(m + 2);
    int qd = (int)get16(m + 4), an = (int)get16(m + 6);
    int off = DNS_HLEN;

    ans->rcode = (int)(flags & 0xF);
    ans->authoritative = (flags & DNS_FLAG_AA) != 0;
    ans->naddrs = 0;
    ans->ttl = 0;
    ans->nchain = 1;
    copy_name(ans->chain[0], qname);

    for (int i = 0; i < qd; i++)
    {
        off = read_name(m, n, off, owner);

        if (off < 0 || off + 4 > n)
            return -1;

        off += 4;
    }

    int count = 0;

    for (int i = 0; i < an; i++)
    {
        rr_t r;

        r.name = off;
        off = read_name(m, n, off, owner);

        if (off < 0 || off + 10 > n)
            return -1;

        r.type = (int)get16(m + off);
        r.class = (int)get16(m + off + 2);
        r.ttl = get32(m + off + 4);
        r.rdlen = (int)get16(m + off + 8);
        r.rdata = off + 10;
        off = r.rdata + r.rdlen;

        if (off > n)
            return -1;

        if (count < DNS_MAX_RRS)
            rrs[count++] = r;
    }

    /* Follow the CNAME chain from the name asked, in whatever order the records came. */
    while (ans->nchain <= DNS_MAX_CHAIN)
    {
        const char *cur = ans->chain[ans->nchain - 1];
        int found = 0;

        for (int i = 0; i < count && !found; i++)
        {
            if (rrs[i].type != TYPE_CNAME || rrs[i].class != CLASS_IN ||
                read_name(m, n, rrs[i].name, owner) < 0 || strcasecmp(owner, cur) != 0)
                continue;

            if (read_name(m, n, rrs[i].rdata, ans->chain[ans->nchain]) < 0)
                return -1;

            ans->nchain++;
            found = 1;
        }

        if (!found)
            break;
    }

    const char *canon = ans->chain[ans->nchain - 1];

    for (int i = 0; i < count && ans->naddrs < DNS_MAX_ADDRS; i++)
    {
        if (rrs[i].type != TYPE_A || rrs[i].class != CLASS_IN || rrs[i].rdlen != 4 ||
            read_name(m, n, rrs[i].name, owner) < 0 || strcasecmp(owner, canon) != 0)
            continue;

        if (ans->naddrs == 0)
            ans->ttl = rrs[i].ttl;

        memcpy(&ans->addrs[ans->naddrs++], m + rrs[i].rdata, 4);
    }

    return 0;
}

static int next_id(void)
{
    static int seeded;

    if (!seeded)
    {
        srand(uptime_ms() ^ ((unsigned int)getpid() << 16));
        seeded = 1;
    }

    return rand() & 0xFFFF;
}

/*
 * Sends the question to server:53 and waits for its response (same id).
 * A connected socket: datagrams from anyone else are not delivered, and a
 * port unreachable comes back as ECONNREFUSED. Returns the length, or -1.
 */
static int exchange(struct in_addr server, const unsigned char *q, int qlen,
                    unsigned char *resp, int size)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);

    if (fd < 0)
        return -1;

    struct sockaddr_in sa;

    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(DNS_PORT);
    sa.sin_addr = server;

    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0 || send(fd, q, (size_t)qlen, 0) < 0)
    {
        int err = errno;

        close(fd);
        errno = err;
        return -1;
    }

    unsigned int deadline = uptime_ms() + DNS_TIMEOUT_MS;

    for (;;)
    {
        int left = (int)(deadline - uptime_ms());

        if (left <= 0)
        {
            close(fd);
            errno = ETIMEDOUT;
            return -1;
        }

        struct timeval tv;

        tv.tv_sec = left / 1000;
        tv.tv_usec = (left % 1000) * 1000;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        int n = (int)recv(fd, resp, (size_t)size, 0);

        if (n < 0)
        {
            if (errno == EAGAIN)
                continue;

            int err = errno;

            close(fd);
            errno = err;
            return -1;
        }

        /* Someone else's id, or not a response: keep waiting. */
        if (n < DNS_HLEN || get16(resp) != get16(q) || !(get16(resp + 2) & DNS_FLAG_QR))
            continue;

        close(fd);
        return n;
    }
}

int dns_query(const char *name, struct in_addr server, struct dns_answer *ans)
{
    unsigned char q[DNS_HLEN + 256 + 4];
    static unsigned char resp[DNS_PACKET_MAX];
    struct in_addr servers[DNS_MAX_SERVERS];
    int nservers;

    int qlen = name ? encode_name(name, q + DNS_HLEN, 256) : -1;

    if (qlen < 0)
    {
        errno = EINVAL;
        return -1;
    }

    put16(q, (unsigned int)next_id());
    put16(q + 2, DNS_FLAG_RD);
    put16(q + 4, 1);                    /* one question */
    put16(q + 6, 0);
    put16(q + 8, 0);
    put16(q + 10, 0);
    qlen += DNS_HLEN;
    put16(q + qlen, TYPE_A);
    put16(q + qlen + 2, CLASS_IN);
    qlen += 4;

    if (server.s_addr)
    {
        servers[0] = server;
        nservers = 1;
    }
    else
    {
        nservers = dns_servers(servers, DNS_MAX_SERVERS);

        if (nservers == 0)
        {
            errno = ENOENT;
            return -1;
        }
    }

    int err = ETIMEDOUT;
    int have_failure = 0;              /* an answer with SERVFAIL/REFUSED is in *ans */

    for (int t = 0; t < DNS_TRIES; t++)
    {
        for (int s = 0; s < nservers; s++)
        {
            int n = exchange(servers[s], q, qlen, resp, sizeof(resp));

            if (n < 0)
            {
                /* Unreachable or refused: no use asking this server again soon. */
                if (errno != ETIMEDOUT)
                    err = errno;
                continue;
            }

            /* Parsed aside: a bad message must not spoil an earlier SERVFAIL answer in *ans. */
            static struct dns_answer tmp;

            if (parse_response(resp, n, name, &tmp) != 0)
            {
                err = EBADMSG;
                continue;
            }

            tmp.server = servers[s];
            *ans = tmp;

            /* A server that could not answer: another one might. */
            if ((ans->rcode == DNS_SERVFAIL || ans->rcode == DNS_REFUSED) &&
                (s + 1 < nservers || t + 1 < DNS_TRIES))
            {
                have_failure = 1;
                continue;
            }

            return 0;
        }
    }

    if (have_failure)
        return 0;

    errno = err;
    return -1;
}

/* ---- Looking up a name ---- */

typedef struct
{
    char canon[DNS_NAME_MAX];
    int naliases;
    char aliases[MAX_ALIASES][DNS_NAME_MAX];
    int naddrs;
    struct in_addr addrs[DNS_MAX_ADDRS];
} lookup_t;

/* name's lines in /etc/hosts (the first one's names, every one's address). 1 if found. */
static int hosts_lookup(const char *name, lookup_t *r)
{
    FILE *f = fopen(HOSTS_FILE, "r");
    char line[512];

    if (!f)
        return 0;

    r->naddrs = 0;

    while (r->naddrs < DNS_MAX_ADDRS && fgets(line, sizeof(line), f))
    {
        char *w[2 + MAX_ALIASES];
        int n = split(line, w, 2 + MAX_ALIASES);
        struct in_addr a;
        int match = 0;

        if (n < 2 || !inet_aton(w[0], &a))
            continue;

        for (int i = 1; i < n && !match; i++)
            match = strcasecmp(w[i], name) == 0;

        if (!match)
            continue;

        if (r->naddrs == 0)
        {
            copy_name(r->canon, w[1]);
            r->naliases = 0;

            for (int i = 2; i < n; i++)
                copy_name(r->aliases[r->naliases++], w[i]);
        }

        r->addrs[r->naddrs++] = a;
    }

    fclose(f);
    return r->naddrs > 0;
}

/* Numeric, /etc/hosts, then DNS. Returns 0, or an h_errno code. */
static int resolve(const char *name, lookup_t *r)
{
    char key[DNS_NAME_MAX];

    memset(r, 0, sizeof(*r));

    if (!name || !*name || copy_name(key, name) != 0)
        return HOST_NOT_FOUND;

    if (inet_aton(key, &r->addrs[0]))
    {
        strcpy(r->canon, key);
        r->naddrs = 1;
        return 0;
    }

    if (hosts_lookup(key, r))
        return 0;

    static struct dns_answer ans;
    struct in_addr any;

    any.s_addr = 0;

    if (dns_query(key, any, &ans) != 0)
        return errno == EINVAL ? HOST_NOT_FOUND : TRY_AGAIN;

    switch (ans.rcode)
    {
        case DNS_NOERROR:
            break;

        case DNS_NXDOMAIN:
            return HOST_NOT_FOUND;

        case DNS_SERVFAIL:
            return TRY_AGAIN;

        default:
            return NO_RECOVERY;
    }

    if (ans.naddrs == 0)
        return NO_DATA;

    strcpy(r->canon, ans.chain[ans.nchain - 1]);

    for (int i = 0; i + 1 < ans.nchain && r->naliases < MAX_ALIASES; i++)
        strcpy(r->aliases[r->naliases++], ans.chain[i]);

    r->naddrs = ans.naddrs;
    memcpy(r->addrs, ans.addrs, sizeof(ans.addrs[0]) * (size_t)ans.naddrs);
    return 0;
}

struct hostent *gethostbyname(const char *name)
{
    static lookup_t r;
    static char *alias_ptrs[MAX_ALIASES + 1];
    static char *addr_ptrs[DNS_MAX_ADDRS + 1];
    static struct hostent he;

    int err = resolve(name, &r);

    if (err)
    {
        h_errno = err;
        return 0;
    }

    for (int i = 0; i < r.naliases; i++)
        alias_ptrs[i] = r.aliases[i];

    alias_ptrs[r.naliases] = 0;

    for (int i = 0; i < r.naddrs; i++)
        addr_ptrs[i] = (char *)&r.addrs[i];

    addr_ptrs[r.naddrs] = 0;

    he.h_name = r.canon;
    he.h_aliases = alias_ptrs;
    he.h_addrtype = AF_INET;
    he.h_length = 4;
    he.h_addr_list = addr_ptrs;

    h_errno = 0;
    return &he;
}

const char *hstrerror(int err)
{
    switch (err)
    {
        case 0:              return "Resolver Error 0 (no error)";
        case HOST_NOT_FOUND: return "Unknown host";
        case TRY_AGAIN:      return "Host name lookup failure";
        case NO_RECOVERY:    return "Unknown server error";
        case NO_DATA:        return "No address associated with name";
        default:             return "Unknown resolver error";
    }
}

void herror(const char *s)
{
    if (s && *s)
        fprintf(stderr, "%s: %s\n", s, hstrerror(h_errno));
    else
        fprintf(stderr, "%s\n", hstrerror(h_errno));
}

/* ---- getaddrinfo ---- */

static const struct
{
    const char *name;
    int port;
} services[] =
{
    { "echo", 7 }, { "ftp", 21 }, { "ssh", 22 }, { "telnet", 23 }, { "smtp", 25 },
    { "domain", 53 }, { "bootps", 67 }, { "bootpc", 68 }, { "tftp", 69 },
    { "http", 80 }, { "ntp", 123 }, { "https", 443 },
};

/* Port (host order) of service, or -1. */
static int service_port(const char *service, int numeric_only)
{
    if (*service >= '0' && *service <= '9')
    {
        long v = 0;

        for (const char *p = service; *p; p++)
        {
            if (*p < '0' || *p > '9')
                return -1;

            v = v * 10 + (*p - '0');

            if (v > 65535)
                return -1;
        }

        return (int)v;
    }

    if (numeric_only)
        return -1;

    for (size_t i = 0; i < sizeof(services) / sizeof(services[0]); i++)
    {
        if (strcmp(services[i].name, service) == 0)
            return services[i].port;
    }

    return -1;
}

static int protocol_of(int socktype, int protocol)
{
    if (protocol)
        return protocol;

    return socktype == SOCK_STREAM ? IPPROTO_TCP : socktype == SOCK_DGRAM ? IPPROTO_UDP : 0;
}

int getaddrinfo(const char *node, const char *service, const struct addrinfo *hints,
                struct addrinfo **res)
{
    int flags = hints ? hints->ai_flags : 0;
    int family = hints ? hints->ai_family : AF_UNSPEC;
    int socktype = hints ? hints->ai_socktype : 0;
    int protocol = hints ? hints->ai_protocol : 0;

    *res = 0;

    if (flags & ~(AI_PASSIVE | AI_CANONNAME | AI_NUMERICHOST | AI_NUMERICSERV))
        return EAI_BADFLAGS;

    if (!node && !service)
        return EAI_NONAME;

    if (!node && (flags & AI_CANONNAME))
        return EAI_BADFLAGS;

    if (family != AF_UNSPEC && family != AF_INET)
        return EAI_FAMILY;

    if (socktype != 0 && socktype != SOCK_STREAM && socktype != SOCK_DGRAM && socktype != SOCK_RAW)
        return EAI_SOCKTYPE;

    /* Which socket types to give: the one asked for, the one the protocol implies, or both. */
    int types[2];
    int ntypes = 0;

    if (socktype)
        types[ntypes++] = socktype;
    else if (protocol == IPPROTO_UDP)
        types[ntypes++] = SOCK_DGRAM;
    else if (protocol == IPPROTO_TCP)
        types[ntypes++] = SOCK_STREAM;
    else
    {
        types[ntypes++] = SOCK_STREAM;
        types[ntypes++] = SOCK_DGRAM;
    }

    int port = 0;

    if (service)
    {
        port = service_port(service, flags & AI_NUMERICSERV);

        if (port < 0)
            return (flags & AI_NUMERICSERV) ? EAI_NONAME : EAI_SERVICE;
    }

    static lookup_t r;

    if (!node)
    {
        memset(&r, 0, sizeof(r));
        r.addrs[0].s_addr = htonl((flags & AI_PASSIVE) ? INADDR_ANY : INADDR_LOOPBACK);
        r.naddrs = 1;
    }
    else if (flags & AI_NUMERICHOST)
    {
        memset(&r, 0, sizeof(r));

        if (!inet_aton(node, &r.addrs[0]))
            return EAI_NONAME;

        strcpy(r.canon, node);
        r.naddrs = 1;
    }
    else
    {
        switch (resolve(node, &r))
        {
            case 0:              break;
            case HOST_NOT_FOUND: return EAI_NONAME;
            case NO_DATA:        return EAI_NODATA;
            case TRY_AGAIN:      return EAI_AGAIN;
            default:             return EAI_FAIL;
        }
    }

    struct addrinfo *head = 0, **tail = &head;

    for (int i = 0; i < r.naddrs; i++)
    {
        for (int t = 0; t < ntypes; t++)
        {
            struct addrinfo *ai = calloc(1, sizeof(*ai) + sizeof(struct sockaddr_in));

            if (!ai)
            {
                freeaddrinfo(head);
                return EAI_MEMORY;
            }

            struct sockaddr_in *sin = (struct sockaddr_in *)(ai + 1);

            sin->sin_family = AF_INET;
            sin->sin_port = htons((uint16_t)port);
            sin->sin_addr = r.addrs[i];

            ai->ai_family = AF_INET;
            ai->ai_socktype = types[t];
            ai->ai_protocol = protocol_of(types[t], protocol);
            ai->ai_addrlen = sizeof(*sin);
            ai->ai_addr = (struct sockaddr *)sin;

            if (!head && (flags & AI_CANONNAME))
            {
                ai->ai_canonname = strdup(r.canon);

                if (!ai->ai_canonname)
                {
                    free(ai);
                    return EAI_MEMORY;
                }
            }

            *tail = ai;
            tail = &ai->ai_next;
        }
    }

    *res = head;
    return 0;
}

void freeaddrinfo(struct addrinfo *res)
{
    while (res)
    {
        struct addrinfo *next = res->ai_next;

        free(res->ai_canonname);
        free(res);
        res = next;
    }
}

const char *gai_strerror(int err)
{
    switch (err)
    {
        case 0:            return "Success";
        case EAI_BADFLAGS: return "Bad value for ai_flags";
        case EAI_NONAME:   return "Name or service not known";
        case EAI_AGAIN:    return "Temporary failure in name resolution";
        case EAI_FAIL:     return "Non-recoverable failure in name resolution";
        case EAI_NODATA:   return "No address associated with hostname";
        case EAI_FAMILY:   return "ai_family not supported";
        case EAI_SOCKTYPE: return "ai_socktype not supported";
        case EAI_SERVICE:  return "Servname not supported for ai_socktype";
        case EAI_MEMORY:   return "Memory allocation failure";
        case EAI_SYSTEM:   return "System error";
        default:           return "Unknown error";
    }
}
