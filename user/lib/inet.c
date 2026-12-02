#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>

int inet_aton(const char *s, struct in_addr *out)
{
    uint32_t addr = 0;

    for (int i = 0; i < 4; i++)
    {
        if (*s < '0' || *s > '9')
            return 0;

        uint32_t v = 0;

        while (*s >= '0' && *s <= '9')
        {
            v = v * 10 + (uint32_t)(*s++ - '0');

            if (v > 255)
                return 0;
        }

        addr = (addr << 8) | v;

        if (i < 3 && *s++ != '.')
            return 0;
    }

    if (*s)
        return 0;

    out->s_addr = htonl(addr);
    return 1;
}

in_addr_t inet_addr(const char *s)
{
    struct in_addr a;

    return inet_aton(s, &a) ? a.s_addr : INADDR_NONE;
}

int inet_pton(int af, const char *src, void *dst)
{
    if (af != AF_INET)
    {
        errno = EAFNOSUPPORT;
        return -1;
    }

    return inet_aton(src, dst);
}

const char *inet_ntop(int af, const void *src, char *dst, socklen_t size)
{
    if (af != AF_INET)
    {
        errno = EAFNOSUPPORT;
        return 0;
    }

    const unsigned char *b = src;
    char tmp[INET_ADDRSTRLEN];
    int n = snprintf(tmp, sizeof(tmp), "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);

    if (n < 0 || (socklen_t)n >= size)
    {
        errno = ENOSPC;
        return 0;
    }

    for (int i = 0; i <= n; i++)
        dst[i] = tmp[i];

    return dst;
}

char *inet_ntoa(struct in_addr in)
{
    static char buf[INET_ADDRSTRLEN];

    inet_ntop(AF_INET, &in, buf, sizeof(buf));
    return buf;
}
