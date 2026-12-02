#include <stdio.h>
#include <string.h>
#include <roxy.h>

/* ifconfig [name]: network interfaces, their link state and counters. */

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

int main(int argc, char **argv)
{
    const char *only = argc > 1 ? argv[1] : 0;
    struct netinfo n;
    int found = 0;

    if (only && only[0] == '-')
    {
        fprintf(stderr, "usage: ifconfig [interface]\n");
        return 2;
    }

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
