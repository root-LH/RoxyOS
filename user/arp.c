#include <stdio.h>
#include <roxy.h>

/* arp: the kernel's ARP cache (IPv4 address -> Ethernet address). */
int main(void)
{
    struct arpinfo e;
    int count = 0;

    for (int slot = 0;; slot++)
    {
        int r = arpinfo(slot, &e);

        if (r < 0)
            break;

        if (r == 0)
            continue;

        if (count++ == 0)
            printf("Address          HWaddress          Iface  State\n");

        char ip[16];
        snprintf(ip, sizeof(ip), "%u.%u.%u.%u", e.ip[0], e.ip[1], e.ip[2], e.ip[3]);

        if (e.state == ARPINFO_REACHABLE)
            printf("%-15s  %02x:%02x:%02x:%02x:%02x:%02x  %-5s  reachable, %us left\n", ip,
                   e.mac[0], e.mac[1], e.mac[2], e.mac[3], e.mac[4], e.mac[5],
                   e.ifname, e.expires);
        else
            printf("%-15s  (incomplete)       %-5s  resolving, %u frame(s) waiting\n", ip,
                   e.ifname, e.pending);
    }

    if (count == 0)
        printf("arp: cache is empty\n");

    return 0;
}
