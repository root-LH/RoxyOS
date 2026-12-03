#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <netdb.h>
#include <arpa/inet.h>

/*
 * host name [server]: asks DNS for name's IPv4 addresses (A records),
 * showing the CNAMEs on the way. The server is /etc/resolv.conf's
 * unless given (an address or a name).
 */

static int usage(void)
{
    fprintf(stderr, "usage: host name [server]\n");
    return 2;
}

/* server argument -> address: a dotted quad, or a name looked up the usual way. */
static int pick_server(const char *arg, struct in_addr *out)
{
    if (inet_aton(arg, out))
        return 0;

    struct hostent *he = gethostbyname(arg);

    if (!he)
    {
        fprintf(stderr, "host: couldn't get address for '%s': %s\n", arg, hstrerror(h_errno));
        return -1;
    }

    memcpy(out, he->h_addr, sizeof(*out));
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2 || argc > 3 || argv[1][0] == '-')
        return usage();

    const char *name = argv[1];
    struct in_addr server;
    struct dns_answer ans;

    if (inet_aton(name, &server))
    {
        fprintf(stderr, "host: %s is an address; reverse lookups (PTR) are not supported\n", name);
        return 1;
    }

    server.s_addr = 0;

    if (argc == 3)
    {
        if (pick_server(argv[2], &server) != 0)
            return 1;

        printf("Using domain server:\nName: %s\nAddress: %s#%d\nAliases: \n\n",
               argv[2], inet_ntoa(server), DNS_PORT);
    }

    if (dns_query(name, server, &ans) != 0)
    {
        if (errno == EINVAL)
            fprintf(stderr, "host: '%s' is not a legal name\n", name);
        else if (errno == ENOENT)
            fprintf(stderr, "host: no name servers in /etc/resolv.conf\n");
        else if (errno == ETIMEDOUT)
            printf(";; connection timed out; no servers could be reached\n");
        else
            fprintf(stderr, "host: %s\n", strerror(errno));

        return 1;
    }

    if (ans.rcode != DNS_NOERROR)
    {
        printf("Host %s not found: %d(%s)\n", name, ans.rcode, dns_rcode_name(ans.rcode));
        return 1;
    }

    for (int i = 0; i + 1 < ans.nchain; i++)
        printf("%s is an alias for %s.\n", ans.chain[i], ans.chain[i + 1]);

    const char *canon = ans.chain[ans.nchain - 1];

    if (ans.naddrs == 0)
        printf("%s has no A record\n", canon);

    for (int i = 0; i < ans.naddrs; i++)
        printf("%s has address %s\n", canon, inet_ntoa(ans.addrs[i]));

    return 0;
}
