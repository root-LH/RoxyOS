#include "../include/net/ethernet.h"
#include "../include/net/net.h"
#include "../include/net/byteorder.h"
#include "../include/string.h"
#include "../include/cpu.h"

const uint8_t eth_broadcast[ETH_ALEN] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

static eth_stats_t stats;

int eth_send(netdev_t *dev, const uint8_t dst[ETH_ALEN], uint16_t ethertype, netbuf_t *nb)
{
    nb->protocol = ethertype;

    if (dev->type == NETDEV_ETHERNET)
    {
        uint8_t *h = netbuf_push(nb, ETH_HLEN);

        if (!h)
        {
            netbuf_free(nb);
            return -1;
        }

        memcpy(h, dst, ETH_ALEN);
        memcpy(h + ETH_ALEN, dev->mac, ETH_ALEN);
        put_be16(h + 12, ethertype);
    }

    return netdev_transmit(dev, nb);
}

void eth_input(netdev_t *dev, netbuf_t *nb)
{
    const uint8_t *h = netbuf_pull(nb, ETH_HLEN);

    if (!h)
    {
        stats.too_short++;
        netbuf_free(nb);
        return;
    }

    /* The card filters already; this also covers frames injected by tests. */
    if (memcmp(h, dev->mac, ETH_ALEN) != 0 && memcmp(h, eth_broadcast, ETH_ALEN) != 0)
    {
        stats.not_for_us++;
        netbuf_free(nb);
        return;
    }

    nb->protocol = get_be16(h + 12);

    net_deliver(dev, nb);
}

void eth_get_stats(eth_stats_t *out)
{
    uint32_t flags = irq_save();
    *out = stats;
    irq_restore(flags);
}
