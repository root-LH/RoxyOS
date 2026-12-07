#include "../include/net/netdev.h"
#include "../include/net/net.h"
#include "../include/net/arp.h"
#include "../include/string.h"
#include "../include/cpu.h"
#include "../include/printk.h"

static netdev_t *devices[NETDEV_MAX];
static int device_count;

int netdev_register(netdev_t *dev)
{
    uint32_t flags = irq_save();

    if (device_count >= NETDEV_MAX)
    {
        irq_restore(flags);
        return -1;
    }

    dev->index = device_count;
    memset(&dev->stats, 0, sizeof(dev->stats));
    devices[device_count++] = dev;

    irq_restore(flags);

    klog("[net] %s: registered, mtu %u, mac %02x:%02x:%02x:%02x:%02x:%02x\n",
         dev->name, dev->mtu, dev->mac[0], dev->mac[1], dev->mac[2],
         dev->mac[3], dev->mac[4], dev->mac[5]);

    return dev->index;
}

void netdev_ethernet_name(char name[NETDEV_NAME_MAX])
{
    int n = 0;

    for (int i = 0; i < device_count; i++)
        n += devices[i]->type == NETDEV_ETHERNET;

    name[0] = 'e';
    name[1] = 't';
    name[2] = 'h';

    if (n >= 10)
    {
        name[3] = (char)('0' + n / 10);
        name[4] = (char)('0' + n % 10);
        name[5] = '\0';
    }
    else
    {
        name[3] = (char)('0' + n);
        name[4] = '\0';
    }
}

int netdev_count(void)
{
    return device_count;
}

netdev_t *netdev_get(int index)
{
    if (index < 0 || index >= device_count)
        return 0;

    return devices[index];
}

netdev_t *netdev_find(const char *name)
{
    for (int i = 0; i < device_count; i++)
    {
        if (strcmp(devices[i]->name, name) == 0)
            return devices[i];
    }

    return 0;
}

void netdev_set_ipv4(netdev_t *dev, uint32_t addr, uint32_t netmask, uint32_t gateway)
{
    arp_flush(dev);

    dev->ipv4_addr = addr;
    dev->ipv4_netmask = netmask;
    dev->ipv4_gateway = gateway;

    klog("[net] %s: inet %u.%u.%u.%u netmask %u.%u.%u.%u gateway %u.%u.%u.%u\n", dev->name,
         addr >> 24, (addr >> 16) & 0xFF, (addr >> 8) & 0xFF, addr & 0xFF,
         netmask >> 24, (netmask >> 16) & 0xFF, (netmask >> 8) & 0xFF, netmask & 0xFF,
         gateway >> 24, (gateway >> 16) & 0xFF, (gateway >> 8) & 0xFF, gateway & 0xFF);

    arp_announce(dev);
}

void netdev_set_up(netdev_t *dev, int up)
{
    if (up)
    {
        if (dev->flags & NETDEV_UP)
            return;

        dev->flags |= NETDEV_UP;
        arp_announce(dev);
    }
    else
    {
        dev->flags &= ~NETDEV_UP;
        arp_flush(dev);
    }

    klog("[net] %s: %s\n", dev->name, up ? "up" : "down");
}

int netdev_transmit(netdev_t *dev, netbuf_t *nb)
{
    uint32_t len = nb->len;

    if (!(dev->flags & NETDEV_UP) || len > (uint32_t)dev->mtu + dev->hard_header_len)
    {
        uint32_t flags = irq_save();
        dev->stats.tx_dropped++;
        irq_restore(flags);

        netbuf_free(nb);
        return -1;
    }

    nb->dev = dev;

    /* Count first: a loopback frame is received inside transmit. */
    uint32_t flags = irq_save();
    dev->stats.tx_packets++;
    dev->stats.tx_bytes += len;
    irq_restore(flags);

    if (dev->transmit(dev, nb) != 0)
    {
        flags = irq_save();
        dev->stats.tx_packets--;
        dev->stats.tx_bytes -= len;
        dev->stats.tx_errors++;
        irq_restore(flags);

        return -1;
    }

    return 0;
}

void netdev_receive(netdev_t *dev, netbuf_t *nb)
{
    uint32_t flags = irq_save();

    nb->dev = dev;

    if (!(dev->flags & NETDEV_UP))
    {
        dev->stats.rx_dropped++;
        irq_restore(flags);

        netbuf_free(nb);
        return;
    }

    dev->stats.rx_packets++;
    dev->stats.rx_bytes += nb->len;

    irq_restore(flags);

    net_rx_enqueue(nb);
}
