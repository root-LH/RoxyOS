#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <netdb.h>
#include <arpa/inet.h>

/*
 * nslookup name [server]: the same question as host (A records), in
 * nslookup's layout: which server answered, then the names and addresses.
 */

static int usage(void)
{
    fprintf(stderr, "usage: nslookup name [server]\n");
    return 2;
}

int main(int argc, char **argv)
{
    if (argc < 2 || argc > 3 || argv[1][0] == '-')
        return usage();

    const char *name = argv[1];
    struct in_addr server;
    struct dns_answer ans;

    server.s_addr = 0;

    if (argc == 3 && !inet_aton(argv[2], &server))
    {
        struct hostent *he = gethostbyname(argv[2]);

        if (!he)
        {
            fprintf(stderr, "nslookup: couldn't get address for '%s': %s\n", argv[2],
                    hstrerror(h_errno));
            return 1;
        }

        memcpy(&server, he->h_addr, sizeof(server));
    }

    if (dns_query(name, server, &ans) != 0)
    {
        if (errno == EINVAL)
            fprintf(stderr, "nslookup: '%s' is not a legal name\n", name);
        else if (errno == ENOENT)
            fprintf(stderr, "nslookup: no name servers in /etc/resolv.conf\n");
        else if (errno == ETIMEDOUT)
            printf(";; connection timed out; no servers could be reached\n");
        else
            fprintf(stderr, "nslookup: %s\n", strerror(errno));

        return 1;
    }

    printf("Server:\t\t%s\n", inet_ntoa(ans.server));
    printf("Address:\t%s#%d\n\n", inet_ntoa(ans.server), DNS_PORT);

    if (ans.rcode != DNS_NOERROR)
    {
        printf("** server can't find %s: %s\n", name, dns_rcode_name(ans.rcode));
        return 1;
    }

    if (!ans.authoritative)
        printf("Non-authoritative answer:\n");

    for (int i = 0; i + 1 < ans.nchain; i++)
        printf("%s\tcanonical name = %s.\n", ans.chain[i], ans.chain[i + 1]);

    const char *canon = ans.chain[ans.nchain - 1];

    if (ans.naddrs == 0)
        printf("*** Can't find %s: No answer\n", canon);

    for (int i = 0; i < ans.naddrs; i++)
        printf("Name:\t%s\nAddress: %s\n", canon, inet_ntoa(ans.addrs[i]));

    return 0;
}
