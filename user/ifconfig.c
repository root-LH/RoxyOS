#include <stdio.h>
#include <string.h>
#include <roxy.h>

/*
 * ifconfig [name]: network interfaces, their addresses, link state and counters.
 * ifconfig name [up|down] [address] [netmask m] [gateway g]: changes them
 * (an address set by hand stops DHCP on that interface).
 * ifconfig name dhcp: gets the address from a DHCP server again.
 */

static void print_flags(unsigned int flags)
{
    printf("flags=%s", (flags & NETIF_UP) ? "UP" : "DOWN");

    if (flags & NETIF_RUNNING)
        printf(",RUNNING");
}

static void show(const struct netinfo *n)
{
    printf("%s: ", n->name);
    print_flags(n->flags);
    printf("  mtu %u", n->mtu);

    if (n->speed)
        printf("  %u Mb/s", n->speed);

    printf("  (%s)\n", n->driver);

    const unsigned char *a = n->inet, *m = n->netmask, *g = n->gateway;

    if (a[0] | a[1] | a[2] | a[3])
    {
        printf("        inet %u.%u.%u.%u  netmask %u.%u.%u.%u", a[0], a[1], a[2], a[3],
               m[0], m[1], m[2], m[3]);

        if (g[0] | g[1] | g[2] | g[3])
            printf("  gateway %u.%u.%u.%u", g[0], g[1], g[2], g[3]);

        printf("\n");

        if (n->dhcp_lease)
        {
            unsigned int s = n->dhcp_lease;

            printf("        dhcp  lease %uh %02um %02us left\n", s / 3600, s / 60 % 60, s % 60);
        }
    }

    if (n->type == NETIF_ETHERNET)
        printf("        ether %02x:%02x:%02x:%02x:%02x:%02x\n", n->mac[0], n->mac[1],
               n->mac[2], n->mac[3], n->mac[4], n->mac[5]);
    else if (n->type == NETIF_LOOPBACK)
        printf("        loopback\n");

    printf("        RX packets %u  bytes %u  dropped %u  errors %u\n",
           n->rx_packets, n->rx_bytes, n->rx_dropped, n->rx_errors);
    printf("        TX packets %u  bytes %u  dropped %u  errors %u\n",
           n->tx_packets, n->tx_bytes, n->tx_dropped, n->tx_errors);
}

/* "10.0.2.15" -> 4 bytes. Returns 0, or -1 if it is not a dotted quad. */
static int parse_ipv4(const char *s, unsigned char out[4])
{
    for (int i = 0; i < 4; i++)
    {
        if (*s < '0' || *s > '9')
            return -1;

        unsigned int v = 0;

        while (*s >= '0' && *s <= '9')
        {
            v = v * 10 + (unsigned int)(*s++ - '0');

            if (v > 255)
                return -1;
        }

        out[i] = (unsigned char)v;

        if (i < 3 && *s++ != '.')
            return -1;
    }

    return *s == '\0' ? 0 : -1;
}

static int usage(void)
{
    fprintf(stderr,
            "usage: ifconfig [interface]\n"
            "       ifconfig interface [up|down] [address] [netmask mask] [gateway addr]\n"
            "       ifconfig interface [up] dhcp\n");
    return 2;
}

/* ifconfig eth0 10.0.2.20 netmask 255.255.255.0 gateway 10.0.2.2 up */
static int configure(const char *name, int argc, char **argv)
{
    struct netconfig cfg;

    memset(&cfg, 0, sizeof(cfg));

    for (int i = 0; i < argc; i++)
    {
        const char *a = argv[i];

        if (strcmp(a, "up") == 0)
            cfg.set |= NETCONF_UP;
        else if (strcmp(a, "down") == 0)
            cfg.set |= NETCONF_DOWN;
        else if (strcmp(a, "dhcp") == 0)
            cfg.set |= NETCONF_DHCP;
        else if (strcmp(a, "netmask") == 0 && i + 1 < argc)
        {
            if (parse_ipv4(argv[++i], cfg.netmask) != 0)
                return usage();

            cfg.set |= NETCONF_NETMASK;
        }
        else if (strcmp(a, "gateway") == 0 && i + 1 < argc)
        {
            if (parse_ipv4(argv[++i], cfg.gateway) != 0)
                return usage();

            cfg.set |= NETCONF_GATEWAY;
        }
        else if (parse_ipv4(a, cfg.inet) == 0)
            cfg.set |= NETCONF_INET;
        else
            return usage();
    }

    if (netconfig(name, &cfg) != 0)
    {
        perror("ifconfig");
        return 1;
    }

    return 0;
}

int main(int argc, char **argv)
{
    const char *only = argc > 1 ? argv[1] : 0;
    struct netinfo n;
    int found = 0;

    if (only && only[0] == '-')
        return usage();

    if (argc > 2)
        return configure(only, argc - 2, argv + 2);

    for (int i = 0; netinfo(i, &n) == 0; i++)
    {
        if (only && strcmp(n.name, only) != 0)
            continue;

        if (found)
            printf("\n");

        show(&n);
        found++;
    }

    if (only && !found)
    {
        fprintf(stderr, "ifconfig: %s: no such interface\n", only);
        return 1;
    }

    return 0;
}
