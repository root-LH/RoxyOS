#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <roxy.h>

/*
 * dnstest: DHCP's results and the resolver (/etc/hosts, getaddrinfo,
 * DNS through QEMU's 10.0.2.3). The DNS part needs eth0 and is skipped
 * without it.
 */

static int failures;

static void check(const char *what, int ok)
{
    printf("%-56s %s\n", what, ok ? "ok" : "FAIL");

    if (!ok)
        failures++;
}

static void skip(const char *what)
{
    printf("%-56s skip\n", what);
}

static int is_addr(const char *addr_bytes, const char *dotted)
{
    struct in_addr a;

    return inet_aton(dotted, &a) && memcmp(addr_bytes, &a, 4) == 0;
}

static int have_eth0(struct netinfo *out)
{
    for (int i = 0; netinfo(i, out) == 0; i++)
    {
        if (strcmp(out->name, "eth0") == 0 && (out->flags & NETIF_UP))
            return 1;
    }

    return 0;
}

static void test_dhcp(void)
{
    struct netinfo n;

    if (!have_eth0(&n))
    {
        skip("DHCP lease on eth0 (no eth0)");
        return;
    }

    /* QEMU's DHCP server hands out 10.0.2.15/24 via 10.0.2.2 for a day. */
    check("eth0 leased 10.0.2.15/24 gateway 10.0.2.2",
          is_addr((char *)n.inet, "10.0.2.15") && is_addr((char *)n.netmask, "255.255.255.0") &&
          is_addr((char *)n.gateway, "10.0.2.2"));
    check("eth0 lease has time left (netinfo dhcp_lease)",
          n.dhcp_lease > 0 && n.dhcp_lease <= 86400);

    struct in_addr s[DNS_MAX_SERVERS];
    int count = dns_servers(s, DNS_MAX_SERVERS);

    check("/etc/resolv.conf names 10.0.2.3 (from DHCP)",
          count >= 1 && s[0].s_addr == inet_addr("10.0.2.3"));
}

static void test_hosts(void)
{
    struct hostent *he = gethostbyname("localhost");

    check("gethostbyname(localhost) from /etc/hosts",
          he && he->h_addrtype == AF_INET && he->h_length == 4 &&
          is_addr(he->h_addr, "127.0.0.1") && !he->h_addr_list[1] &&
          strcmp(he->h_name, "localhost") == 0 && he->h_aliases[0] &&
          strcmp(he->h_aliases[0], "localhost.localdomain") == 0);

    he = gethostbyname("LocalHost.LocalDomain.");
    check("alias, any case, trailing dot -> canonical name",
          he && strcmp(he->h_name, "localhost") == 0 && is_addr(he->h_addr, "127.0.0.1"));

    he = gethostbyname("10.0.2.15");
    check("gethostbyname(dotted quad) needs no lookup",
          he && is_addr(he->h_addr, "10.0.2.15") && strcmp(he->h_name, "10.0.2.15") == 0);

    char longname[300];

    memset(longname, 'a', sizeof(longname) - 1);
    longname[sizeof(longname) - 1] = '\0';

    check("empty, empty label, 299-char names: HOST_NOT_FOUND",
          !gethostbyname("") && h_errno == HOST_NOT_FOUND &&
          !gethostbyname("a..b") && h_errno == HOST_NOT_FOUND &&
          !gethostbyname(longname) && h_errno == HOST_NOT_FOUND);
}

static int port_of(const struct addrinfo *ai)
{
    return ntohs(((struct sockaddr_in *)ai->ai_addr)->sin_port);
}

static int addr_is(const struct addrinfo *ai, const char *dotted)
{
    return ai->ai_family == AF_INET && ai->ai_addrlen == sizeof(struct sockaddr_in) &&
           ((struct sockaddr_in *)ai->ai_addr)->sin_family == AF_INET &&
           ((struct sockaddr_in *)ai->ai_addr)->sin_addr.s_addr == inet_addr(dotted);
}

static void test_getaddrinfo(void)
{
    struct addrinfo hints, *res;
    int r;

    memset(&hints, 0, sizeof(hints));
    hints.ai_flags = AI_PASSIVE;
    r = getaddrinfo(0, "8080", &hints, &res);
    check("passive, no node: 0.0.0.0:8080 for TCP and UDP",
          r == 0 && addr_is(res, "0.0.0.0") && port_of(res) == 8080 &&
          res->ai_socktype == SOCK_STREAM && res->ai_protocol == IPPROTO_TCP && res->ai_next &&
          res->ai_next->ai_socktype == SOCK_DGRAM && res->ai_next->ai_protocol == IPPROTO_UDP &&
          !res->ai_next->ai_next);

    if (r == 0)
        freeaddrinfo(res);

    memset(&hints, 0, sizeof(hints));
    hints.ai_socktype = SOCK_DGRAM;
    r = getaddrinfo(0, "domain", &hints, &res);
    check("no node, service name: 127.0.0.1:53, UDP only",
          r == 0 && addr_is(res, "127.0.0.1") && port_of(res) == 53 && !res->ai_next);

    if (r == 0)
        freeaddrinfo(res);

    memset(&hints, 0, sizeof(hints));
    hints.ai_flags = AI_CANONNAME;
    hints.ai_protocol = IPPROTO_UDP;
    r = getaddrinfo("gateway", "67", &hints, &res);
    check("gateway (/etc/hosts) with AI_CANONNAME",
          r == 0 && addr_is(res, "10.0.2.2") && port_of(res) == 67 &&
          res->ai_socktype == SOCK_DGRAM && res->ai_canonname &&
          strcmp(res->ai_canonname, "gateway") == 0 && !res->ai_next);

    if (r == 0)
        freeaddrinfo(res);

    memset(&hints, 0, sizeof(hints));
    r = getaddrinfo("1.2.3.4", 0, &hints, &res);
    check("dotted quad, no service: port 0",
          r == 0 && addr_is(res, "1.2.3.4") && port_of(res) == 0 && !res->ai_canonname);

    if (r == 0)
        freeaddrinfo(res);

    hints.ai_flags = AI_NUMERICHOST;
    int numeric_host = getaddrinfo("localhost", 0, &hints, &res);

    hints.ai_flags = AI_NUMERICSERV;
    int numeric_serv = getaddrinfo("1.2.3.4", "http", &hints, &res);

    hints.ai_flags = 0;
    int bad_service = getaddrinfo("1.2.3.4", "no-such-service", &hints, &res);
    int no_node = getaddrinfo(0, 0, &hints, &res);
    int big_port = getaddrinfo("1.2.3.4", "65536", &hints, &res);

    hints.ai_flags = 0x8000;
    int bad_flags = getaddrinfo("1.2.3.4", 0, &hints, &res);

    hints.ai_flags = 0;
    hints.ai_family = 10;
    int bad_family = getaddrinfo("1.2.3.4", 0, &hints, &res);

    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = 99;
    int bad_type = getaddrinfo("1.2.3.4", 0, &hints, &res);

    check("errors: NONAME, SERVICE, BADFLAGS, FAMILY, SOCKTYPE",
          numeric_host == EAI_NONAME && numeric_serv == EAI_NONAME &&
          bad_service == EAI_SERVICE && no_node == EAI_NONAME && big_port == EAI_SERVICE &&
          bad_flags == EAI_BADFLAGS && bad_family == EAI_FAMILY && bad_type == EAI_SOCKTYPE);

    check("gai_strerror / hstrerror",
          strcmp(gai_strerror(EAI_NONAME), "Name or service not known") == 0 &&
          strcmp(hstrerror(HOST_NOT_FOUND), "Unknown host") == 0);
}

static void test_dns(void)
{
    struct netinfo n;

    if (!have_eth0(&n))
    {
        skip("DNS through 10.0.2.3 (no eth0)");
        return;
    }

    struct hostent *he = gethostbyname("example.com");
    int count = 0;

    for (int i = 0; he && he->h_addr_list[i]; i++)
        count++;

    check("gethostbyname(example.com) over DNS", he && count >= 1 && he->h_length == 4);

    struct dns_answer ans;
    struct in_addr any;

    any.s_addr = 0;

    int r = dns_query("www.github.com", any, &ans);

    check("www.github.com: CNAME followed to an address",
          r == 0 && ans.rcode == DNS_NOERROR && ans.nchain >= 2 &&
          strcmp(ans.chain[0], "www.github.com") == 0 && ans.naddrs >= 1 &&
          ans.server.s_addr == inet_addr("10.0.2.3"));

    r = dns_query("no-such-host.invalid", any, &ans);
    check("no-such-host.invalid: NXDOMAIN", r == 0 && ans.rcode == DNS_NXDOMAIN && !ans.naddrs);

    he = gethostbyname("no-such-host.invalid");
    check("  gethostbyname -> HOST_NOT_FOUND", !he && h_errno == HOST_NOT_FOUND);

    struct addrinfo *res;

    check("  getaddrinfo -> EAI_NONAME",
          getaddrinfo("no-such-host.invalid", "80", 0, &res) == EAI_NONAME);

    r = getaddrinfo("example.com", "http", 0, &res);
    check("getaddrinfo(example.com, http): port 80, TCP then UDP",
          r == 0 && port_of(res) == 80 && res->ai_socktype == SOCK_STREAM && res->ai_next &&
          res->ai_next->ai_socktype == SOCK_DGRAM);

    if (r == 0)
        freeaddrinfo(res);

    struct in_addr lo;

    inet_aton("127.0.0.1", &lo);
    errno = 0;
    r = dns_query("example.com", lo, &ans);
    check("no server on 127.0.0.1:53: ECONNREFUSED", r == -1 && errno == ECONNREFUSED);

    struct in_addr nobody;

    inet_aton("10.0.2.77", &nobody);
    errno = 0;

    unsigned int t0 = uptime_ms();

    r = dns_query("example.com", nobody, &ans);

    unsigned int took = uptime_ms() - t0;

    check("silent server 10.0.2.77: ETIMEDOUT after 2 tries of 2s",
          r == -1 && errno == ETIMEDOUT && took >= 3900 && took < 6000);
}

int main(void)
{
    test_dhcp();
    test_hosts();
    test_getaddrinfo();
    test_dns();

    printf("%d failure(s)\n", failures);
    return failures;
}
